// SPDX-License-Identifier: Apache-2.0

#include "BackupRequirementSupport.hpp"
#include "ManagedBackupController.hpp"
#include "ManagedBackupCore.hpp"
#include "SettingsLocation.hpp"
#include "TableState.hpp"

#include <Lightweight/SqlBackup.hpp>
#include <Lightweight/SqlConnectInfo.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlQueryFormatter.hpp>

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>

#include <QtCore/QDateTime>
#include <QtCore/QDeadlineTimer>
#include <QtCore/QDebug>
#include <QtCore/QMetaObject>
#include <QtCore/QRunnable>
#include <QtCore/QSettings>
#include <QtCore/QStandardPaths>
#include <RestoreReportFormat.hpp>
#include <Secrets/ProfileCipher.hpp>
#include <Secrets/SecretResolver.hpp>

namespace DbtoolGui
{

namespace
{
    auto const* kKeyBackupFolder = "backup/folder";

    /// Converts a Qt path string into a `std::filesystem::path` losslessly.
    ///
    /// `QString::toStdString()` yields UTF-8, but MSVC's `fs::path(std::string)`
    /// decodes narrow input in the process' active code page — so a non-ASCII
    /// backup folder (`C:\Users\Müller\Sicherungen`) turns into mojibake and the
    /// archives land somewhere the user never picked. UTF-16 is the native
    /// encoding of both `QString` and the Windows path API, and converts
    /// correctly to UTF-8 on POSIX.
    /// @param value Path as held by the GUI.
    /// @return The same path, encoding-preserved.
    [[nodiscard]] std::filesystem::path ToPath(QString const& value)
    {
        return std::filesystem::path { value.toStdU16String() };
    }

    /// Converts a `std::filesystem::path` back into a `QString` for display.
    /// The inverse of `ToPath`: `path::string()` would re-encode into the
    /// active code page on Windows (lossy, and throwing for unrepresentable
    /// characters), so the UTF-16 form is used instead.
    /// @param value Path to render.
    /// @return The path as a Qt string.
    [[nodiscard]] QString FromPath(std::filesystem::path const& value)
    {
        return QString::fromStdU16String(value.u16string());
    }

    /// One archive's status, as a scan found it.
    struct ArchiveScan
    {
        QString profileName;
        ManagedBackup::ArchiveStatus status;
    };

    /// What one archive-status scan of the backup folder found.
    struct StatusScan
    {
        /// Why the folder cannot be used; empty when it can.
        QString folderProblem;
        std::vector<ArchiveScan> archives;
    };

    /// Checks @p folder and stats each profile's archive in it; filesystem work only, safe on any thread.
    [[nodiscard]] StatusScan ScanStatus(std::filesystem::path const& folder, std::vector<std::string> const& profileNames)
    {
        auto scan = StatusScan {};
        if (auto usable = ManagedBackup::CheckWritableFolder(folder); !usable)
            scan.folderProblem = QString::fromStdString(usable.error());
        for (auto const& entry: ManagedBackup::PlanArchiveNames(profileNames))
            scan.archives.push_back({ .profileName = QString::fromStdString(entry.profileName),
                                      .status = ManagedBackup::ScanArchive(folder / entry.fileName) });
        return scan;
    }

    /// Converts a std::filesystem file time to QDateTime (UTC-based).
    [[nodiscard]] QDateTime ToQDateTime(std::filesystem::file_time_type tp)
    {
        auto const sys = std::chrono::clock_cast<std::chrono::system_clock>(tp);
        auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(sys.time_since_epoch()).count();
        return QDateTime::fromMSecsSinceEpoch(ms);
    }

    /// Runs a `std::function<void()>` on a `QThreadPool`. Copied verbatim
    /// from `BackupRunner.cpp` — kept file-local so both runners can carry a
    /// copyable worker closure without sharing a header.
    class FunctionTask final: public QRunnable
    {
      public:
        explicit FunctionTask(std::function<void()> fn):
            _fn(std::move(fn))
        {
            setAutoDelete(true);
        }
        void run() override
        {
            // QRunnable::run() must not let exceptions escape (Qt terminates
            // the process if one does), so every exception is swallowed
            // here; logging keeps a silent worker failure debuggable.
            try
            {
                _fn();
            }
            catch (std::exception const& e)
            {
                qWarning() << "ManagedBackupController: worker task threw:" << e.what();
            }
            catch (...)
            {
                qWarning() << "ManagedBackupController: worker task threw a non-standard exception.";
            }
        }

      private:
        std::function<void()> _fn;
    };

    /// Maps a backup/restore progress state onto the GUI's log-line
    /// severity.
    /// @param state Progress state reported by `SqlBackup`.
    /// @return The corresponding `LogLevel`.
    [[nodiscard]] LogLevel LevelForState(Lightweight::SqlBackup::Progress::State state)
    {
        switch (state)
        {
            case Lightweight::SqlBackup::Progress::State::Error:
                return LogLevel::Error;
            case Lightweight::SqlBackup::Progress::State::Warning:
                return LogLevel::Warning;
            default:
                return LogLevel::Info;
        }
    }

    /// ProgressManager that forwards SqlBackup progress onto a target
    /// QObject's `logLine` / `tableProgress` signals *and* keeps the inherited
    /// error tally.
    ///
    /// Deriving from `ErrorTrackingProgressManager` (rather than the bare
    /// `ProgressManager`) is load-bearing: neither `SqlBackup::Backup` nor
    /// `SqlBackup::Restore` throws when an individual table fails — the failure
    /// is reported as `Progress::State::Error` and the call returns normally.
    /// `ErrorCount()` is the only signal that a run was partial, and the base
    /// class' implementation is a hard-coded `0`, so a manager derived straight
    /// from `ProgressManager` reports success for a backup that silently lost
    /// tables. `dbtool` gates its exit code on exactly this counter.
    class EmittingProgressManager: public Lightweight::SqlBackup::ErrorTrackingProgressManager
    {
      public:
        EmittingProgressManager(QObject* target, QString profileName):
            _target(target),
            _profileName(std::move(profileName))
        {
        }

        void Update(Lightweight::SqlBackup::Progress const& p) override
        {
            Lightweight::SqlBackup::ErrorTrackingProgressManager::Update(p);
            if (p.state == Lightweight::SqlBackup::Progress::State::Error)
            {
                std::scoped_lock const lock(_failedMutex);
                // A table reports an error per unreadable chunk plus a terminal one: it counts once.
                // An error naming no table counts once per distinct message.
                if (p.tableName.empty() || p.tableName == "Unknown")
                    _unnamedErrors.emplace(p.message);
                else
                    _failedTables.emplace(p.tableName);
            }

            auto const table = QString::fromStdString(std::string { p.tableName });
            auto const msg = QStringLiteral("[%1] %2 rows: %3")
                                 .arg(table)
                                 .arg(p.currentRows)
                                 .arg(QString::fromStdString(std::string { p.message }));
            auto const level = LevelForState(p.state);
            // Both signals are queued: the target pointer is read now (worker
            // thread) and every arg is copied into the queued event. The
            // manager is a stack local in RunBackups()/RunRestore() that may be
            // destroyed the instant Backup()/Restore() returns, so capturing
            // `this` in a deferred lambda (as an earlier version did) would
            // dereference freed storage on the GUI thread. Nothing here
            // outlives this call.
            QMetaObject::invokeMethod(
                _target, "logLine", Qt::QueuedConnection, Q_ARG(QString, msg), Q_ARG(DbtoolGui::LogLevel, level));

            auto const total = p.totalRows ? static_cast<qint64>(*p.totalRows) : qint64 { -1 };
            QMetaObject::invokeMethod(_target,
                                      "tableProgress",
                                      Qt::QueuedConnection,
                                      Q_ARG(QString, _profileName),
                                      Q_ARG(QString, table),
                                      Q_ARG(quint64, static_cast<quint64>(p.currentRows)),
                                      Q_ARG(qint64, total),
                                      Q_ARG(QString, TableStateString(p.state)),
                                      Q_ARG(QString, QString::fromStdString(std::string { p.message })));
        }

        void AllDone() override {}

        /// Forwards SqlBackup's post-schema-scan table count to the GUI, so the
        /// detail panel's "n / total tables" denominator is fixed for the whole
        /// run instead of growing as tables are first reported.
        /// @param totalTables Number of tables the run will process.
        void SetTotalTables(size_t totalTables) override
        {
            // Queued for the same reason as the signals in Update(): this
            // manager is a worker-thread stack local that may die the moment
            // Backup()/Restore() returns, so every argument is copied into the
            // event and nothing here outlives the call.
            QMetaObject::invokeMethod(_target,
                                      "tableTotalKnown",
                                      Qt::QueuedConnection,
                                      Q_ARG(QString, _profileName),
                                      Q_ARG(int, static_cast<int>(totalTables)));
        }

        /// Counts what failed, once per table rather than once per error update.
        /// @param report What the restore reported as failed; tables it names count even if no
        ///        error update named them.
        /// @return Distinct failed tables plus distinct errors that name no table.
        [[nodiscard]] std::size_t FailureCount(Lightweight::SqlBackup::RestoreReport const& report) const
        {
            auto const lock = std::scoped_lock { _failedMutex };
            auto tables = _failedTables;
            for (auto const& table: report.tables)
                tables.insert(table.tableName);
            tables.insert(report.incompleteTables.begin(), report.incompleteTables.end());
            // The report counts errors that name no table itself (unattributedChunkErrors); only
            // without a report, such as after an early exit, do their messages stand in for it.
            auto const unnamedErrors = report.HasFailures() ? std::size_t { 0 } : _unnamedErrors.size();
            return tables.size() + unnamedErrors + report.unattributedChunkErrors;
        }

      private:
        QObject* _target;
        QString _profileName;
        mutable std::mutex _failedMutex;
        /// The tables an error update named.
        std::unordered_set<std::string> _failedTables;
        /// The distinct messages of the error updates that named no table.
        std::unordered_set<std::string> _unnamedErrors;
    };

    /// Worker-thread count for SqlBackup (same policy as BackupRunner).
    [[nodiscard]] unsigned BackupConcurrency() noexcept
    {
        auto const hw = std::thread::hardware_concurrency();
        return std::clamp(hw == 0 ? 1U : hw, 1U, 8U);
    }

    /// Managed-backup archives prefer zstd (fast restore decompress) and
    /// fall back to deflate when libzip lacks zstd support.
    [[nodiscard]] Lightweight::SqlBackup::BackupSettings ManagedBackupSettings()
    {
        using Lightweight::SqlBackup::CompressionMethod;
        auto const method = Lightweight::SqlBackup::IsCompressionMethodSupported(CompressionMethod::Zstd)
                                ? CompressionMethod::Zstd
                                : CompressionMethod::Deflate;
        return Lightweight::SqlBackup::BackupSettings { .method = method, .level = 6 };
    }

    /// Message for a run that finished without throwing but reported
    /// table-level errors — the "silently lost tables" case.
    /// @param errorCount Number of `Progress::State::Error` events observed.
    /// @return One-line, user-displayable explanation.
    [[nodiscard]] QString PartialBackupMessage(std::size_t errorCount)
    {
        return QStringLiteral("%1 table(s) failed to back up — the incomplete archive was discarded and the "
                              "previous one kept. Fix the reported errors and run the backup again.")
            .arg(errorCount);
    }

    /// Message for a restore that reported table-level errors. A restore is not
    /// transactional (each archived table is dropped, recreated and loaded
    /// individually), so a table whose `CREATE TABLE` failed stays dropped —
    /// the user must be told the target is no longer trustworthy.
    /// @param errorCount Number of `Progress::State::Error` events observed.
    /// @return One-line, user-displayable explanation.
    [[nodiscard]] QString PartialRestoreMessage(std::size_t errorCount)
    {
        return QStringLiteral("%1 table(s) failed to restore. The restore is not transactional: tables are dropped "
                              "and recreated one at a time, so the target database may be left INCOMPLETE — do not "
                              "use it before a successful re-run.")
            .arg(errorCount);
    }

    /// Default `BackupOperation`: the real `SqlBackup::Backup` call.
    void RunSqlBackup(std::filesystem::path const& outputFile,
                      std::string const& connectionString,
                      std::string const& schema,
                      Lightweight::SqlBackup::ProgressManager& progress)
    {
        Lightweight::SqlBackup::Backup(outputFile,
                                       Lightweight::SqlConnectionString { connectionString },
                                       BackupConcurrency(),
                                       progress,
                                       schema,
                                       "*",
                                       {},
                                       ManagedBackupSettings());
    }

    /// Default `ConnectionProbe`: opens and closes a real connection.
    bool ProbeConnection(std::string const& connectionString)
    {
        auto probe = Lightweight::SqlConnection { std::nullopt };
        return probe.Connect(Lightweight::SqlConnectionString { connectionString });
    }

    /// Hands a plaintext password over to `handler` (queued onto the GUI thread) as soon as a connection
    /// with it succeeds, so that it can be stored encrypted before the run does anything else. A failed
    /// connection proves nothing and is left to the run itself to report. Encrypted and `secretRef`
    /// passwords need nothing, and no connection is probed for them.
    /// @param target Object whose thread runs the handler.
    /// @param handler The injected handler; empty means nobody wants to know.
    /// @param probe Opens a connection to tell whether the password works.
    /// @param profile The profile about to be used.
    /// @param connectionString The profile's resolved connection string, carrying the password.
    void EncryptPlaintextPasswordOnceConnectable(QObject* target,
                                                 ManagedBackupController::PlaintextPasswordVerifiedHandler const& handler,
                                                 ManagedBackupController::ConnectionProbe const& probe,
                                                 Lightweight::Config::Profile const& profile,
                                                 std::string const& connectionString)
    {
        if (!handler || profile.password.empty() || Lightweight::Secrets::ProfileCipher::IsEncrypted(profile.password))
            return;
        if (!probe(connectionString))
            return;
        QMetaObject::invokeMethod(target, [handler, profile] { handler(profile); }, Qt::QueuedConnection);
    }

    /// Returns the schema a restore of @p archiveFile passes on. A target profile's schema is a default:
    /// one that names a schema of a multi-schema archive is dropped. A schema typed for a custom target
    /// goes through as given, so the restore refuses it there.
    std::string RestoreSchemaFor(std::filesystem::path const& archiveFile,
                                 std::string const& connectionString,
                                 std::string const& schema,
                                 bool fromProfile)
    {
        if (!fromProfile || schema.empty())
            return schema;
        auto probe = Lightweight::SqlConnection { std::nullopt };
        bool const caseInsensitive = probe.Connect(Lightweight::SqlConnectionString { connectionString })
                                     && probe.QueryFormatter().IdentifiersAreCaseInsensitive();
        return Lightweight::SqlBackup::DefaultRestoreSchema(archiveFile, schema, caseInsensitive);
    }

    /// The schema @p schema names for `schema_backups`: empty for a list of schemas, like the CLI.
    std::string RecordSchemaOf(std::string const& schema)
    {
        return schema.contains(',') ? std::string {} : schema;
    }

    /// Writes the record of a run on the worker; any failure comes back as an error rather than a throw.
    /// @return Why the record was not written; empty when it was.
    std::optional<Lightweight::Tools::BackupRecordError> WriteRecord(BackupRunner::Recorder const& recorder,
                                                                     BackupRunner::Operation operation,
                                                                     std::filesystem::path const& archive,
                                                                     std::string const& connectionString,
                                                                     std::string const& schema,
                                                                     Lightweight::Tools::BackupStart const& start)
    {
        try
        {
            if (auto const recorded = recorder.record(operation, archive, connectionString, schema, start); !recorded)
                return recorded.error();
        }
        catch (std::exception const& e)
        {
            return Lightweight::Tools::BackupRecordError { .kind = Lightweight::Tools::BackupRecordError::Kind::WriteFailed,
                                                           .message = e.what() };
        }
        return std::nullopt;
    }

    /// Verifies @p archive with the recorder's verification; any failure comes back as an error rather than a throw.
    /// @return Why the archive is bad; empty when it passes.
    std::optional<Lightweight::Tools::BackupRecordError> VerifyArchiveFile(BackupRunner::Recorder const& recorder,
                                                                           std::filesystem::path const& archive)
    {
        try
        {
            return recorder.verifyArchive(archive);
        }
        catch (std::exception const& e)
        {
            return Lightweight::Tools::BackupRecordError {
                .kind = Lightweight::Tools::BackupRecordError::Kind::VerificationFailed, .message = e.what()
            };
        }
    }

    /// Default `RestoreOperation`: the real `SqlBackup::Restore` call.
    Lightweight::SqlBackup::RestoreReport RunSqlRestore(std::filesystem::path const& archiveFile,
                                                        std::string const& connectionString,
                                                        std::string const& schema,
                                                        Lightweight::SqlBackup::ProgressManager& progress)
    {
        return Lightweight::SqlBackup::Restore(
            archiveFile, Lightweight::SqlConnectionString { connectionString }, BackupConcurrency(), progress, schema);
    }
} // namespace

bool ManagedBackupController::WaitForDone(std::chrono::milliseconds timeout)
{
    auto const deadline = timeout == std::chrono::milliseconds::max() ? QDeadlineTimer { QDeadlineTimer::Forever }
                                                                      : QDeadlineTimer { timeout };
    auto const runDone = _pool.waitForDone(deadline);
    auto const remaining =
        deadline.isForever() ? std::chrono::milliseconds::max() : std::chrono::milliseconds { deadline.remainingTime() };
    return _statusWorker.WaitForDone(remaining) && runDone;
}

ManagedBackupController::ManagedBackupController(QObject* parent):
    QObject(parent),
    _backupOperation(&RunSqlBackup),
    _restoreOperation(&RunSqlRestore),
    _recorder(DefaultBackupRecorder()),
    _connectionProbe(&ProbeConnection),
    _backupFolder(QSettings().value(QString::fromLatin1(kKeyBackupFolder)).toString())
{
    // One worker: profiles are backed up strictly sequentially; per-table
    // parallelism happens inside SqlBackup itself.
    _pool.setMaxThreadCount(1);

    // Route structured per-table progress into the per-profile table models.
    // tableProgress is emitted queued from the worker; this connection runs
    // the routing on the GUI thread (auto connection, same-thread delivery).
    connect(this, &ManagedBackupController::tableProgress, this, &ManagedBackupController::RouteTableProgress);
    connect(this, &ManagedBackupController::tableTotalKnown, this, &ManagedBackupController::RouteTableTotal);
}

void ManagedBackupController::setBackupFolder(QString const& folder)
{
    if (_backupFolder == folder)
        return;
    _backupFolder = folder;
    QSettings().setValue(QString::fromLatin1(kKeyBackupFolder), folder);
    emit backupFolderChanged();
    requestStatusRefresh();
}

QString ManagedBackupController::effectiveBackupFolder() const
{
    return _backupFolder.isEmpty() ? defaultBackupFolder() : _backupFolder;
}

QString ManagedBackupController::defaultBackupFolder() const
{
    if (!_configuredBackupFolder.isEmpty())
        return _configuredBackupFolder;
    if (auto const settingsDirectory = qEnvironmentVariable(SettingsDirectoryVariable); !settingsDirectory.isEmpty())
        return settingsDirectory + QStringLiteral("/backups");
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/backups");
}

void ManagedBackupController::setConfiguredBackupFolder(QString const& folder)
{
    if (_configuredBackupFolder == folder)
        return;
    _configuredBackupFolder = folder;
    emit backupFolderChanged();
    requestStatusRefresh();
}

void ManagedBackupController::setProfiles(std::vector<Lightweight::Config::Profile> profiles)
{
    _profiles = std::move(profiles);
    QStringList names;
    names.reserve(static_cast<int>(_profiles.size()));
    for (auto const& profile: _profiles)
        names << QString::fromStdString(profile.name);
    _status.resetProfiles(names);
    requestStatusRefresh();
}

void ManagedBackupController::setBusyProbe(std::function<bool()> probe)
{
    _busyProbe = std::move(probe);
}

void ManagedBackupController::setBackupOperation(BackupOperation operation)
{
    _backupOperation = operation ? std::move(operation) : BackupOperation { &RunSqlBackup };
}

void ManagedBackupController::setRecorder(BackupRunner::Recorder recorder)
{
    _recorder = DefaultBackupRecorder();
    if (recorder.captureStart)
        _recorder.captureStart = std::move(recorder.captureStart);
    if (recorder.verifyArchive)
        _recorder.verifyArchive = std::move(recorder.verifyArchive);
    if (recorder.record)
        _recorder.record = std::move(recorder.record);
}

void ManagedBackupController::setRecordPolicy(RecordPolicy policy)
{
    _recordPolicy = std::move(policy);
}

void ManagedBackupController::setRestoreOperation(RestoreOperation operation)
{
    _restoreOperation = operation ? std::move(operation) : RestoreOperation { &RunSqlRestore };
}

void ManagedBackupController::setPlaintextPasswordVerifiedHandler(PlaintextPasswordVerifiedHandler handler)
{
    _onPlaintextPasswordVerified = std::move(handler);
}

void ManagedBackupController::setConnectionProbe(ConnectionProbe probe)
{
    _connectionProbe = probe ? std::move(probe) : ConnectionProbe { &ProbeConnection };
}

void ManagedBackupController::SetFolderProblem(QString problem)
{
    if (_folderProblem == problem)
        return;
    _folderProblem = std::move(problem);
    emit folderProblemChanged();
}

void ManagedBackupController::RouteTableProgress(QString const& profile,
                                                 QString const& table,
                                                 quint64 current,
                                                 qint64 total,
                                                 QString const& state,
                                                 QString const& message)
{
    if (auto* tables = _status.tablesFor(profile))
        tables->applyProgress(table, current, total, state, message);
}

void ManagedBackupController::RouteTableTotal(QString const& profile, int totalTables)
{
    if (auto* tables = _status.tablesFor(profile))
        tables->setTotalTables(totalTables);
}

namespace
{
    [[nodiscard]] std::vector<std::string> ProfileNames(std::vector<Lightweight::Config::Profile> const& profiles)
    {
        auto names = std::vector<std::string> {};
        names.reserve(profiles.size());
        for (auto const& profile: profiles)
            names.push_back(profile.name);
        return names;
    }

    void ApplyStatusScan(StatusScan const& scan, BackupStatusListModel& model)
    {
        for (auto const& [profileName, status]: scan.archives)
            model.setArchiveStatus(profileName,
                                   status.exists,
                                   static_cast<qulonglong>(status.sizeBytes),
                                   status.exists ? ToQDateTime(status.mtime) : QDateTime {});
    }
} // namespace

void ManagedBackupController::requestStatusRefresh()
{
    auto const generation = ++_statusGeneration;
    auto* self = this;
    auto const post = [self, generation](StatusScan scan) {
        QMetaObject::invokeMethod(
            self,
            [self, generation, scan = std::move(scan)] {
                if (generation != self->_statusGeneration)
                    return;
                self->SetFolderProblem(scan.folderProblem);
                ApplyStatusScan(scan, self->_status);
                emit self->statusRefreshed();
            },
            Qt::QueuedConnection);
    };
    _statusWorker.Enqueue([post,
                           folder = ToPath(effectiveBackupFolder()),
                           names = ProfileNames(_profiles)] { post(ScanStatus(folder, names)); },
                          [post](std::exception const& e) {
                              post(StatusScan { .folderProblem = QString::fromUtf8(e.what()), .archives = {} });
                          });
}

bool ManagedBackupController::StartRunGuard(char const* what)
{
    if (phase() != Phase::Idle)
    {
        emit logLine(QStringLiteral("%1: a backup/restore run is already in progress.").arg(QLatin1String(what)),
                     LogLevel::Warning);
        return false;
    }
    if (_busyProbe && _busyProbe())
    {
        emit logLine(QStringLiteral("%1: another operation is busy (migration in progress?).").arg(QLatin1String(what)),
                     LogLevel::Warning);
        return false;
    }
    return true;
}

namespace
{
    /// Why a run cannot use @p folder, prefixed with @p what; empty when it can. Checked on the run's worker.
    [[nodiscard]] QString FolderFailure(std::filesystem::path const& folder, QString const& what)
    {
        if (auto usable = ManagedBackup::CheckWritableFolder(folder); !usable)
            return QStringLiteral("%1: %2").arg(what, QString::fromStdString(usable.error()));
        return {};
    }
} // namespace

std::optional<ManagedBackup::ArchivePlanEntry> ManagedBackupController::PlanEntryFor(std::string const& name) const
{
    std::vector<std::string> names;
    names.reserve(_profiles.size());
    for (auto const& profile: _profiles)
        names.push_back(profile.name);
    auto plan = ManagedBackup::PlanArchiveNames(names);
    for (auto& entry: plan)
        if (entry.profileName == name)
            return std::move(entry);
    return std::nullopt;
}

void ManagedBackupController::backupAll()
{
    RunBackups(_profiles, "Backup all");
}

void ManagedBackupController::backupProfile(QString const& name)
{
    auto const stdName = name.toStdString();
    auto const it = std::ranges::find(_profiles, stdName, &Lightweight::Config::Profile::name);
    if (it == _profiles.end())
    {
        emit logLine(QStringLiteral("Backup: unknown profile '%1'.").arg(name), LogLevel::Error);
        return;
    }
    // Honour the collision flag from the full-list plan: a single-profile plan
    // could never collide with itself, so without this check a profile whose
    // sanitized name matches an earlier one would overwrite that profile's
    // archive.
    if (auto const entry = PlanEntryFor(stdName); entry && entry->collision)
    {
        emit logLine(QStringLiteral("Backup: profile '%1' archive name '%2' collides with another profile — "
                                    "rename the profile.")
                         .arg(name, QString::fromStdString(entry->fileName)),
                     LogLevel::Error);
        return;
    }
    RunBackups({ *it }, "Backup");
}

void ManagedBackupController::RunBackups(std::vector<Lightweight::Config::Profile> profiles, char const* what)
{
    if (!StartRunGuard(what))
        return;
    _runKind = RunKind::Backup;

    // Plan against the FULL profile list (via PlanEntryFor) so a single-profile
    // run sees the same collision flag backupAll would — a plan built from only
    // the profiles handed in here could never flag a name clash. `profiles` is
    // always a subset of `_profiles`, so every entry resolves; the fallback
    // keeps the vectors aligned defensively.
    std::vector<ManagedBackup::ArchivePlanEntry> plan;
    plan.reserve(profiles.size());
    for (auto const& profile: profiles)
    {
        if (auto entry = PlanEntryFor(profile.name); entry)
            plan.push_back(std::move(*entry));
        else
            plan.push_back(
                ManagedBackup::ArchivePlanEntry { .profileName = profile.name,
                                                  .fileName = ManagedBackup::SanitizeArchiveName(profile.name) + ".zip",
                                                  .collision = false });
    }
    auto const folder = ToPath(effectiveBackupFolder());

    _phase.store(Phase::Running, std::memory_order_release);
    emit phaseChanged();
    for (auto const& entry: plan)
        _status.setRunState(QString::fromStdString(entry.profileName), QStringLiteral("queued"));

    auto* self = this;
    // The operation is copied into the task now, on the GUI thread, so the
    // worker never reads the member while another thread could replace it.
    auto backupOperation = _backupOperation;
    auto recorder = _recorder;
    auto onPlaintextPasswordVerified = _onPlaintextPasswordVerified;
    auto connectionProbe = _connectionProbe;
    // Which backups are recorded is decided now, on the GUI thread, where the policy reads its state.
    auto recordedProfiles = std::set<std::string> {};
    if (_recordPolicy)
        for (auto const& profile: profiles)
            if (_recordPolicy(profile.name))
                recordedProfiles.insert(profile.name);
    // QThreadPool::start() takes ownership of the raw pointer (it deletes
    // the task after run() returns, since setAutoDelete(true) is set in the
    // constructor); release() makes that ownership transfer explicit.
    auto task = std::make_unique<FunctionTask>([self,
                                                recordedProfiles = std::move(recordedProfiles),
                                                profiles = std::move(profiles),
                                                plan = std::move(plan),
                                                folder,
                                                what = QString::fromLatin1(what),
                                                backupOperation = std::move(backupOperation),
                                                recorder = std::move(recorder),
                                                onPlaintextPasswordVerified = std::move(onPlaintextPasswordVerified),
                                                connectionProbe = std::move(connectionProbe)] {
        if (auto const failure = FolderFailure(folder, what); !failure.isEmpty())
        {
            QMetaObject::invokeMethod(
                self,
                [self, failure, plan] {
                    for (auto const& entry: plan)
                        self->_status.setRunState(
                            QString::fromStdString(entry.profileName), QStringLiteral("failed"), failure);
                    self->_phase.store(Phase::Idle, std::memory_order_release);
                    emit self->phaseChanged();
                    self->requestStatusRefresh();
                    emit self->logLine(failure, LogLevel::Error);
                    emit self->finished(false, failure);
                },
                Qt::QueuedConnection);
            return;
        }
        auto resolver = Lightweight::Secrets::MakeNonInteractiveResolver();
        int okCount = 0;
        int failCount = 0;
        for (auto const& [profile, entry]: std::views::zip(profiles, plan))
        {
            auto const qname = QString::fromStdString(profile.name);
            auto const setState = [self, qname](QString const& state, QString const& error = {}) {
                QMetaObject::invokeMethod(
                    self,
                    [self, qname, state, error] { self->_status.setRunState(qname, state, error); },
                    Qt::QueuedConnection);
            };
            if (entry.collision)
            {
                ++failCount;
                setState(QStringLiteral("failed"),
                         QStringLiteral("archive name collides with another profile — rename the profile"));
                continue;
            }
            auto const cs = ManagedBackup::ResolveConnectionString(profile, resolver);
            if (!cs)
            {
                ++failCount;
                setState(QStringLiteral("failed"), QString::fromStdString(cs.error()));
                continue;
            }
            EncryptPlaintextPasswordOnceConnectable(self, onPlaintextPasswordVerified, connectionProbe, profile, *cs);
            setState(QStringLiteral("running"));
            // Fresh run for this profile: drop any table rows from a previous
            // run before new progress arrives (queued onto the GUI thread).
            QMetaObject::invokeMethod(
                self,
                [self, qname] {
                    if (auto* tables = self->status()->tablesFor(qname))
                        tables->clearTables();
                },
                Qt::QueuedConnection);
            auto const finalPath = folder / entry.fileName;
            auto const tmpPath = ManagedBackup::TempArchivePath(finalPath);
            auto const recordSchema = RecordSchemaOf(profile.schema);
            auto const reportRecord = [self, qname](QString const& message) {
                QMetaObject::invokeMethod(
                    self, "recordResult", Qt::QueuedConnection, Q_ARG(QString, qname), Q_ARG(QString, message));
            };
            auto const warnUnrecorded = [self, reportRecord](QString const& message) {
                QMetaObject::invokeMethod(self,
                                          "logLine",
                                          Qt::QueuedConnection,
                                          Q_ARG(QString, message),
                                          Q_ARG(DbtoolGui::LogLevel, LogLevel::Warning));
                reportRecord(message);
            };
            // The record keeps the migration history as it was before the backup read any data. A backup the
            // policy does not record reads nothing of it either (#719).
            auto const recordBackup = recordedProfiles.contains(profile.name);
            auto start = std::optional<Lightweight::Tools::BackupStart> {};
            auto captureWarning = QString {};
            try
            {
                if (recordBackup)
                    start = recorder.captureStart(*cs, recordSchema);
            }
            catch (std::exception const& e)
            {
                captureWarning =
                    DescribeUnrecorded(BackupRunner::Operation::Backup,
                                       { .kind = Lightweight::Tools::BackupRecordError::Kind::WriteFailed,
                                         .message = std::string { "could not read the migration history: " } + e.what() });
            }
            try
            {
                EmittingProgressManager pm(self, qname);
                backupOperation(tmpPath, *cs, profile.schema, pm);
                // `SqlBackup::Backup` does NOT throw when individual tables
                // fail: the per-chunk exception is caught, the table is marked
                // failed, and the failure is reported only as a
                // `Progress::State::Error` event. Committing regardless would
                // replace the last good archive with one that silently lost
                // tables and mark the profile "ok". The error tally is the only
                // way to notice, so it decides whether the temporary archive is
                // promoted at all.
                if (auto const errorCount = pm.ErrorCount(); errorCount > 0)
                    throw std::runtime_error(PartialBackupMessage(errorCount).toStdString());
                // A bad archive must never replace the last good one, nor appear where none existed.
                if (auto const failure = VerifyArchiveFile(recorder, tmpPath))
                    throw std::runtime_error(DescribeUnrecorded(BackupRunner::Operation::Backup, *failure).toStdString());
                if (auto committed = ManagedBackup::CommitArchive(tmpPath, finalPath); !committed)
                    throw std::runtime_error(committed.error());
                // The archive is in place either way, so a record that cannot be written only warns. A backup
                // not asked to record leaves the database as it found it.
                if (recordBackup)
                {
                    if (!start)
                        warnUnrecorded(captureWarning);
                    else if (auto const failure = WriteRecord(
                                 recorder, BackupRunner::Operation::Backup, finalPath, *cs, recordSchema, *start))
                        warnUnrecorded(DescribeUnrecorded(BackupRunner::Operation::Backup, *failure));
                    else
                        reportRecord({});
                }
                ++okCount;
                setState(QStringLiteral("ok"));
            }
            catch (std::exception const& e)
            {
                ++failCount;
                std::error_code ec;
                std::filesystem::remove(tmpPath, ec);
                auto const reason = QString::fromUtf8(e.what());
                setState(QStringLiteral("failed"), reason);
                QMetaObject::invokeMethod(self,
                                          "logLine",
                                          Qt::QueuedConnection,
                                          Q_ARG(QString, QStringLiteral("Backup of '%1' failed: %2").arg(qname, reason)),
                                          Q_ARG(DbtoolGui::LogLevel, LogLevel::Error));
            }
        }
        auto const summary = QString::fromStdString(ManagedBackup::FormatRunSummary(okCount, failCount));
        auto const ok = failCount == 0;
        QMetaObject::invokeMethod(
            self,
            [self, ok, summary] {
                self->_phase.store(Phase::Idle, std::memory_order_release);
                emit self->phaseChanged();
                self->requestStatusRefresh();
                emit self->finished(ok, summary);
            },
            Qt::QueuedConnection);
    });
    _pool.start(task.release());
}

void ManagedBackupController::restoreArchive(QString const& archiveProfile, QString const& targetProfile)
{
    RunRestore(archiveProfile, targetProfile, {}, {});
}

void ManagedBackupController::restoreArchiveToConnectionString(QString const& archiveProfile,
                                                               QString const& connectionString,
                                                               QString const& schema)
{
    RunRestore(archiveProfile, {}, connectionString, schema);
}

void ManagedBackupController::RunRestore(QString const& archiveProfile,
                                         QString const& targetProfileName,
                                         QString const& rawConnectionString,
                                         QString const& schema)
{
    if (!StartRunGuard("Restore"))
        return;
    _runKind = RunKind::Restore;

    std::optional<Lightweight::Config::Profile> targetProfile;
    auto effectiveSchema = schema;
    if (!targetProfileName.isEmpty())
    {
        auto const it = std::ranges::find(_profiles, targetProfileName.toStdString(), &Lightweight::Config::Profile::name);
        if (it == _profiles.end())
        {
            emit logLine(QStringLiteral("Restore: unknown target profile '%1'.").arg(targetProfileName), LogLevel::Error);
            return;
        }
        targetProfile = *it;
        effectiveSchema = QString::fromStdString(it->schema);
    }

    // Resolve the archive file name via the full-list plan so restore agrees
    // with backup on which file belongs to which profile, and refuse before any
    // destructive work when the source profile's name collides with another —
    // otherwise a restore could read (and overwrite the target with) the wrong
    // profile's data. Unknown archive names (not a configured profile) fall
    // back to a plain sanitize, matching the earlier behaviour.
    auto const archiveEntry = PlanEntryFor(archiveProfile.toStdString());
    if (archiveEntry && archiveEntry->collision)
    {
        emit logLine(QStringLiteral("Restore: profile '%1' archive name '%2' collides with another profile — "
                                    "rename the profile.")
                         .arg(archiveProfile, QString::fromStdString(archiveEntry->fileName)),
                     LogLevel::Error);
        return;
    }
    auto const fileName =
        archiveEntry ? archiveEntry->fileName : ManagedBackup::SanitizeArchiveName(archiveProfile.toStdString()) + ".zip";
    auto const archivePath = ToPath(effectiveBackupFolder()) / fileName;
    if (!ManagedBackup::ScanArchive(archivePath).exists)
    {
        emit logLine(
            QStringLiteral("Restore: no managed archive for '%1' (expected %2).").arg(archiveProfile, FromPath(archivePath)),
            LogLevel::Error);
        return;
    }

    _phase.store(Phase::Running, std::memory_order_release);
    emit phaseChanged();

    auto* self = this;
    auto const archiveName = archiveProfile;
    auto const rawCs = rawConnectionString.toStdString();
    auto const schemaStd = effectiveSchema.toStdString();
    // Copied on the GUI thread — see the note in RunBackups().
    auto restoreOperation = _restoreOperation;
    auto recorder = _recorder;
    auto onPlaintextPasswordVerified = _onPlaintextPasswordVerified;
    auto connectionProbe = _connectionProbe;
    // See the ownership-transfer note in RunBackups(): QThreadPool::start()
    // deletes the task after run() (setAutoDelete(true)); release() makes
    // that explicit.
    auto task = std::make_unique<FunctionTask>([self,
                                                archivePath,
                                                targetProfile,
                                                rawCs,
                                                schemaStd,
                                                archiveName,
                                                restoreOperation = std::move(restoreOperation),
                                                recorder = std::move(recorder),
                                                onPlaintextPasswordVerified = std::move(onPlaintextPasswordVerified),
                                                connectionProbe = std::move(connectionProbe)] {
        if (auto const failure = FolderFailure(archivePath.parent_path(), QStringLiteral("Restore")); !failure.isEmpty())
        {
            QMetaObject::invokeMethod(
                self,
                [self, failure] {
                    self->_phase.store(Phase::Idle, std::memory_order_release);
                    emit self->phaseChanged();
                    emit self->logLine(failure, LogLevel::Error);
                    emit self->finished(false, failure);
                },
                Qt::QueuedConnection);
            return;
        }
        auto cs = rawCs;
        if (targetProfile)
        {
            auto resolver = Lightweight::Secrets::MakeNonInteractiveResolver();
            auto const resolved = ManagedBackup::ResolveConnectionString(*targetProfile, resolver);
            if (!resolved)
            {
                auto const message = QString::fromStdString(resolved.error());
                QMetaObject::invokeMethod(
                    self,
                    [self, message] {
                        self->_phase.store(Phase::Idle, std::memory_order_release);
                        emit self->phaseChanged();
                        emit self->logLine(message, LogLevel::Error);
                        emit self->finished(false, message);
                    },
                    Qt::QueuedConnection);
                return;
            }
            cs = *resolved;
            EncryptPlaintextPasswordOnceConnectable(self, onPlaintextPasswordVerified, connectionProbe, *targetProfile, cs);
        }
        QString summary;
        bool ok = true;
        try
        {
            EmittingProgressManager pm(self, archiveName);
            auto const restoreSchema = RestoreSchemaFor(archivePath, cs, schemaStd, targetProfile.has_value());
            auto const report = restoreOperation(archivePath, cs, restoreSchema, pm);
            // Like Backup(), Restore() reports a table it could not
            // recreate as a `Progress::State::Error` and carries on — see
            // `CreateTablesInOrder`, which drops the archived table first
            // and only then tries to create it. Without this check a
            // restore that dropped tables it never recreated would be
            // reported as a success.
            if (auto const errorCount = pm.ErrorCount(); errorCount > 0 || report.HasFailures())
            {
                ok = false;
                summary = PartialRestoreMessage(pm.FailureCount(report));
                // Which rows and cells failed, beside the per-table error lines already logged.
                for (auto const& line: Lightweight::Tools::DescribeRestoreReport(report))
                    QMetaObject::invokeMethod(self,
                                              "logLine",
                                              Qt::QueuedConnection,
                                              Q_ARG(QString, QString::fromStdString(line)),
                                              Q_ARG(DbtoolGui::LogLevel, LogLevel::Error));
            }
            else
            {
                summary = QStringLiteral("Restore read %1").arg(FromPath(archivePath));
                // The data is restored either way, so a record that cannot be written only warns.
                auto recordMessage = QString {};
                if (auto const failure = WriteRecord(
                        recorder, BackupRunner::Operation::Restore, archivePath, cs, RecordSchemaOf(restoreSchema), {}))
                {
                    recordMessage = DescribeUnrecorded(BackupRunner::Operation::Restore, *failure);
                    QMetaObject::invokeMethod(self,
                                              "logLine",
                                              Qt::QueuedConnection,
                                              Q_ARG(QString, recordMessage),
                                              Q_ARG(DbtoolGui::LogLevel, LogLevel::Warning));
                }
                QMetaObject::invokeMethod(
                    self,
                    "recordResult",
                    Qt::QueuedConnection,
                    Q_ARG(QString, targetProfile ? QString::fromStdString(targetProfile->name) : QString {}),
                    Q_ARG(QString, recordMessage));
            }
        }
        catch (std::exception const& e)
        {
            ok = false;
            // A restore that threw part-way through is just as
            // non-transactional as one that reported table errors: whatever
            // it had already dropped stays dropped.
            summary = QStringLiteral("%1 The target database may be left INCOMPLETE — do not use it before a "
                                     "successful re-run.")
                          .arg(QString::fromUtf8(e.what()));
        }
        QMetaObject::invokeMethod(
            self,
            [self, ok, summary] {
                self->_phase.store(Phase::Idle, std::memory_order_release);
                emit self->phaseChanged();
                if (!ok)
                    emit self->logLine(summary, LogLevel::Error);
                emit self->finished(ok, summary);
            },
            Qt::QueuedConnection);
    });
    _pool.start(task.release());
}

} // namespace DbtoolGui
