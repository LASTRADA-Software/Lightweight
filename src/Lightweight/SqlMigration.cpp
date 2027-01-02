// SPDX-License-Identifier: Apache-2.0

#include "AsciiCase.hpp"
#include "DataBinder/SqlVariant.hpp"
#include "DataMapper/DataMapper.hpp"
#include "LiveSchemaIndex.hpp"
#include "PostgreSqlForeignKeys.hpp"
#include "QueryFormatter/SQLiteFormatter.hpp"
#include "SchemaComparison.hpp"
#include "SqlAdvisoryLock.hpp"
#include "SqlBackup/Sha256.hpp"
#include "SqlColumnText.hpp"
#include "SqlConnection.hpp"
#include "SqlErrorDetection.hpp"
#include "SqlLogger.hpp"
#include "SqlMigration.hpp"
#include "SqlQuery/MigrationPlanText.hpp"
#include "SqlSchema.hpp"
#include "SqlServerDependentObjects.hpp"
#include "SqlTextScan.hpp"
#include "SqlTransaction.hpp"
#include "UnicodeUpgradeProgress.hpp"
#include "Utils.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <functional>
#include <limits>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <version>

namespace Lightweight::SqlMigration
{

using ::Lightweight::detail::ClosingQuote;
using ::Lightweight::detail::ContainsKeyword;
using ::Lightweight::detail::SkipComment;
using ::Lightweight::detail::SkipOpaque;
using ::Lightweight::detail::SkipQuoted;

namespace
{
    /// Compose a single-line summary suitable for `what()`. The detailed
    /// breakdown (title/step/sql/driver msg) lives in the structured fields;
    /// this keeps the base `std::runtime_error::what()` short enough for
    /// single-line terminal output while still naming the failing migration.
    std::string FormatMigrationWhat(MigrationException::Operation op,
                                    MigrationTimestamp timestamp,
                                    std::string_view title,
                                    std::size_t stepIndex,
                                    SqlErrorInfo const& driverError)
    {
        auto const* const verb = op == MigrationException::Operation::Apply ? "apply" : "rollback";
        return std::format(
            "Failed to {} migration {} '{}' at step {}: {}", verb, timestamp.value, title, stepIndex, driverError.message);
    }

    /// Convert a (possibly empty) author string into the storage form used by
    /// `SchemaMigration::author`. Empty input maps to `std::nullopt` so the row
    /// is rendered with a SQL NULL rather than an empty `VARCHAR(128)`.
    std::optional<SqlString<128>> MakeOptionalSqlString128(std::string_view value)
    {
        if (value.empty())
            return std::nullopt;
        return SqlString<128> { value };
    }

    /// Same as `MakeOptionalSqlString128`, sized for `SchemaMigration::description`.
    std::optional<SqlString<1024>> MakeOptionalSqlString1024(std::string_view value)
    {
        if (value.empty())
            return std::nullopt;
        return SqlString<1024> { value };
    }
} // namespace

MigrationException::MigrationException(Operation operation,
                                       MigrationTimestamp timestamp,
                                       std::string title,
                                       std::size_t stepIndex,
                                       std::string failedSql,
                                       SqlErrorInfo driverError):
    // Reconstruct the SqlException base with a message that names the migration
    // — so every existing `catch (SqlException const&)` path still sees useful
    // context in `info().message` and `what()` without having to know about
    // the new type. Keep the native driver fields intact.
    SqlException(SqlErrorInfo { .nativeErrorCode = driverError.nativeErrorCode,
                                .sqlState = driverError.sqlState,
                                .message = FormatMigrationWhat(operation, timestamp, title, stepIndex, driverError) }),
    _operation { operation },
    _timestamp { timestamp },
    _title { std::move(title) },
    _stepIndex { stepIndex },
    _failedSql { std::move(failedSql) },
    _driverMessage { std::move(driverError.message) }
{
}

void MigrationManager::AddMigration(MigrationBase const* migration)
{
    // Check for duplicate timestamps
    auto const timestamp = migration->GetTimestamp();
    auto const it =
        std::ranges::find_if(_migrations, [timestamp](MigrationBase const* m) { return m->GetTimestamp() == timestamp; });

    if (it != _migrations.end())
    {
        throw std::runtime_error(std::format("Duplicate migration timestamp {} detected: '{}' conflicts with '{}'",
                                             timestamp.value,
                                             migration->GetTitle(),
                                             (*it)->GetTitle()));
    }

    _migrations.emplace_back(migration);
    _migrations.sort([](MigrationBase const* a, MigrationBase const* b) { return a->GetTimestamp() < b->GetTimestamp(); });
}

MigrationManager& MigrationManager::GetInstance()
{
    static MigrationManager instance;
    return instance;
}

MigrationManager::MigrationList const& MigrationManager::GetAllMigrations() const noexcept
{
    return _migrations;
}

MigrationBase const* MigrationManager::GetMigration(MigrationTimestamp timestamp) const noexcept
{
    auto const it = std::ranges::find_if(
        _migrations, [timestamp](MigrationBase const* migration) { return migration->GetTimestamp() == timestamp; });
    return it != std::end(_migrations) ? *it : nullptr;
}

void MigrationManager::RemoveMigration(MigrationBase const* migration) noexcept
{
    _migrations.remove(migration);
}

void MigrationManager::RemoveAllMigrations()
{
    _migrations.clear();
}

struct SchemaMigration
{
    Field<uint64_t, PrimaryKey::AutoAssign> version;
    Field<std::optional<SqlString<65>>> checksum;      // SHA-256 hex (64 chars + null, optional for backward compatibility)
    Field<std::optional<SqlDateTime>> applied_at;      // Timestamp when migration was applied
    Field<std::optional<SqlString<128>>> author;       // Optional author recorded from MigrationBase::GetAuthor()
    Field<std::optional<SqlString<1024>>> description; // Optional long-form description
    Field<std::optional<uint64_t>>
        execution_duration_ms; // Wall-clock duration of Up() in milliseconds (null for MarkAsApplied)

    static constexpr std::string_view TableName = "schema_migrations";
};

DataMapper& MigrationManager::GetDataMapper()
{
    // Read before connecting, as for the pool: a default replaced meanwhile can only make the mapper
    // look stale early (one reconnect too many), never current late.
    auto const generation = SqlConnection::DefaultConnectInfoGeneration();
    if (!_dataMapper)
    {
        _dataMapper = std::make_unique<DataMapper>();
        _dataMapperGeneration = generation;
    }
    // Generation 0 means this copy of the library never had a default set, as in a plugin that links
    // Lightweight statically and reaches the host's manager from a hook: it keeps the host's mapper.
    else if (generation != _dataMapperGeneration && generation != 0)
    {
        *_dataMapper = DataMapper {}; // in place: references handed out earlier stay valid
        _dataMapperGeneration = generation;
    }
    return *_dataMapper;
}

void MigrationManager::CloseDataMapper()
{
    _dataMapper.reset();
}

void MigrationManager::SetCompatPolicy(CompatPolicy policy)
{
    _compatPolicy = std::move(policy);
}

MigrationManager::CompatPolicy const& MigrationManager::GetCompatPolicy() const noexcept
{
    return _compatPolicy;
}

void MigrationManager::ComposeCompatPolicy(CompatPolicy policy)
{
    if (!policy)
        return;
    if (!_compatPolicy)
    {
        _compatPolicy = std::move(policy);
        return;
    }
    // Compose: both policies are consulted and their flag sets unioned per migration.
    _compatPolicy = [lhs = std::move(_compatPolicy), rhs = std::move(policy)](MigrationBase const& m) {
        auto flags = lhs(m);
        auto extra = rhs(m);
        flags.insert(extra.begin(), extra.end());
        return flags;
    };
}

std::set<std::string> MigrationManager::CompatFlagsFor(MigrationBase const& migration) const
{
    if (!_compatPolicy)
        return {};
    return _compatPolicy(migration);
}

void MigrationManager::CreateMigrationHistory()
{
    try
    {
        GetDataMapper().CreateTable<SchemaMigration>();
    }
    catch (SqlException const& ex)
    {
        // Only ignore "table already exists" errors - re-throw any other errors
        if (!IsTableAlreadyExistsError(ex.info(), GetDataMapper().Connection().ServerType()))
        {
            throw;
        }
        // Table already exists - this is expected, continue
        AddMissingHistoryColumns();
    }
}

namespace
{
    /// Rejects schema names that would let SQL fragments escape the
    /// `SET search_path TO "<schema>", public` template. We're not trying to
    /// be liberal: the schema name is supplied by an operator via `--schema`
    /// or a profile/GUI input, and a strict ASCII identifier whitelist
    /// covers `dbo`, `lasa`, `public`, etc. without requiring quote-doubling.
    bool IsSafeSchemaIdentifier(std::string_view schema) noexcept
    {
        if (schema.empty())
            return false;
        return std::ranges::all_of(schema, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        });
    }
} // namespace

bool IsValidSchemaName(std::string_view schema) noexcept
{
    return IsSafeSchemaIdentifier(schema);
}

void MigrationManager::SetDefaultSchema(std::string schema)
{
    if (schema == _defaultSchema)
        return;

    if (!schema.empty() && !IsSafeSchemaIdentifier(schema))
        throw std::invalid_argument(std::format(
            "MigrationManager::SetDefaultSchema: rejecting schema name '{}' — only [A-Za-z0-9_] is permitted.", schema));

    _defaultSchema = std::move(schema);

    // Reset and (re-)install the post-connect hook. Always reset first so a
    // previously-installed schema hook from this manager doesn't leak when
    // the user clears the schema by passing an empty string. We don't try to
    // compose with hooks installed by other callers — at the time this
    // method is invoked (dbtool/GUI startup, before any connection has been
    // opened) there are typically none, and the test helper hooks in
    // `Utils.hpp` install themselves *per test* so they'll override us
    // freely.
    SqlConnection::ResetPostConnectedHook();

    if (_defaultSchema.empty())
        return;

    auto schemaCopy = _defaultSchema;
    SqlConnection::SetPostConnectedHook([schemaCopy = std::move(schemaCopy)](SqlConnection& conn) {
        auto const* formatter = SqlQueryFormatter::Get(conn.ServerType());
        if (formatter == nullptr)
            return;
        auto const statement = formatter->SetDefaultSchemaStatement(schemaCopy);
        if (statement.empty())
            return; // DBMS has no session-level default-schema concept.
        SqlStatement stmt(conn);
        (void) stmt.ExecuteDirect(statement);
        // The server takes the name of a schema that does not exist, and then goes on with the next one.
        auto const query = formatter->SchemaExistsQuery(schemaCopy);
        if (!query.empty() && stmt.ExecuteDirectScalar<int>(query).value_or(0) == 0)
            throw std::runtime_error(std::format("There is no schema '{}' in the database.", schemaCopy));
    });
}

std::string_view MigrationManager::DefaultSchema() const noexcept
{
    return _defaultSchema;
}

std::string_view MigrationManager::ChosenSchema() const
{
    auto const& formatter = GetDataMapper().Connection().QueryFormatter();
    return formatter.SetDefaultSchemaStatement(_defaultSchema).empty() ? std::string_view {} : _defaultSchema;
}

namespace
{
    /// One row of the migration history, as far as every release has written it.
    struct HistoryEntry
    {
        MigrationTimestamp timestamp;
        std::string checksum; ///< Empty when none was recorded.
    };

    /// @brief Reads the migration history, in timestamp order.
    ///
    /// Reads only the columns the first release already had, because reading must not change the table.
    /// @param connection The connection to read from.
    /// @param schema The schema of the table; empty for the one unqualified names lead to. Without it, the table of
    /// another schema in the search path would be read where the chosen one has none.
    /// @return The entries, or nothing when the table does not exist. Any other error is thrown: to take it for an
    /// empty history would run every migration again.
    std::optional<std::vector<HistoryEntry>> ReadMigrationHistory(SqlConnection& connection, std::string_view schema)
    {
        try
        {
            auto stmt = SqlStatement { connection };
            auto cursor = stmt.ExecuteDirect(
                std::format(R"(SELECT "version", "checksum" FROM {} ORDER BY "version")",
                            connection.QueryFormatter().QualifiedTableName(schema, SchemaMigration::TableName)));
            auto entries = std::vector<HistoryEntry> {};
            while (cursor.FetchRow())
            {
                auto const version = cursor.GetColumn<uint64_t>(1);
                auto const checksum = cursor.GetNullableColumn<SqlString<65>>(2);
                entries.push_back({ .timestamp = MigrationTimestamp { version },
                                    .checksum = checksum ? std::string { checksum->str() } : std::string {} });
            }
            return entries;
        }
        catch (SqlException const& error)
        {
            if (!IsTableNotFoundError(error.info(), connection.ServerType()))
                throw;
            return std::nullopt;
        }
    }
} // namespace

std::vector<MigrationTimestamp> MigrationManager::GetAppliedMigrationIds() const
{
    auto result = std::vector<MigrationTimestamp> {};

    // Database half: read `schema_migrations` rows when the table exists. When it does not (fresh DB, or
    // any read-only command issued before the first apply), only the overlay counts. We deliberately
    // *do not* create the table here — read paths must remain side-effect free so `dbtool status`
    // against an untouched legacy database neither writes nor requires write permissions.
    if (auto const history = ReadMigrationHistory(GetDataMapper().Connection(), ChosenSchema()))
        std::ranges::transform(*history, std::back_inserter(result), &HistoryEntry::timestamp);
    else
        Log("schema_migrations does not exist yet");

    // Overlay half: merge any virtually-applied IDs (populated by plugin
    // post-init hooks) that the caller wants to be observable as applied even
    // before `schema_migrations` has been materialised. Both inputs are sorted
    // ascending; `set_union` produces a deduplicated, sorted result in one
    // pass.
    if (!_virtualAppliedIds.empty())
    {
        auto merged = std::vector<MigrationTimestamp> {};
        merged.reserve(result.size() + _virtualAppliedIds.size());
        std::ranges::set_union(result, _virtualAppliedIds, std::back_inserter(merged));
        result = std::move(merged);
    }

    return result;
}

void MigrationManager::AddVirtualAppliedMigrations(std::span<MigrationTimestamp const> timestamps)
{
    if (timestamps.empty())
        return;

    // Merge into the existing overlay, preserving the sorted+deduped invariant
    // so `GetAppliedMigrationIds`'s `set_union` stays correct on subsequent
    // calls. Sort the incoming chunk in-place via a local copy so the caller's
    // span is not mutated.
    auto incoming = std::vector<MigrationTimestamp> { timestamps.begin(), timestamps.end() };
    std::ranges::sort(incoming);
    auto const [removeBegin, removeEnd] = std::ranges::unique(incoming);
    incoming.erase(removeBegin, removeEnd);

    auto merged = std::vector<MigrationTimestamp> {};
    merged.reserve(_virtualAppliedIds.size() + incoming.size());
    std::ranges::set_union(_virtualAppliedIds, incoming, std::back_inserter(merged));
    _virtualAppliedIds = std::move(merged);
}

void MigrationManager::ClearVirtualAppliedMigrations()
{
    _virtualAppliedIds.clear();
}

void MigrationManager::SetLogSink(LogSink sink)
{
    _logSink = std::move(sink);
}

void MigrationManager::Log(std::string_view message) const
{
    if (_logSink)
        _logSink(message);
}

std::size_t MigrationManager::SkippedExistingRowCount() const noexcept
{
    return _skippedExistingRowCount;
}

void MigrationManager::AddPreMigrateStep(std::string title, PreMigrateStepOptions options, PreMigrateStep step)
{
    if (!step)
        throw std::invalid_argument(std::format("Pre-migrate step \"{}\" has no code.", title));
    if (std::ranges::contains(_preMigrateSteps, title, &RegisteredPreMigrateStep::title))
        throw std::invalid_argument(std::format("Duplicate pre-migrate step \"{}\".", title));
    _preMigrateSteps.push_back({ .title = std::move(title), .options = std::move(options), .run = std::move(step) });
}

std::vector<PreMigrateStepInfo> MigrationManager::GetPreMigrateSteps() const
{
    auto steps = std::vector<PreMigrateStepInfo> {};
    steps.reserve(_preMigrateSteps.size());
    for (auto const& step: _preMigrateSteps)
        steps.push_back(
            { .title = step.title, .declaresBackupRequirement = static_cast<bool>(step.options.requiresBackup) });
    return steps;
}

void MigrationManager::RemoveAllPreMigrateSteps() noexcept
{
    _preMigrateSteps.clear();
}

PreMigrateStepsOutcome MigrationManager::RunPreMigrateSteps(ProgressTask& parent, ExecutionMode mode)
{
    // A copy: a step that registers or removes steps must not invalidate this loop.
    auto const steps = _preMigrateSteps;
    if (steps.empty())
        return PreMigrateStepsOutcome::Completed;
    auto& connection = GetDataMapper().Connection();
    for (auto const& step: steps)
    {
        if (parent.IsCancellationRequested())
            return PreMigrateStepsOutcome::Cancelled;
        auto const task = parent.BeginSubTask(step.title, 0);
        try
        {
            step.run(connection, *this, *task, mode);
        }
        catch (std::exception const& error)
        {
            task->Fail(error.what());
            throw PreMigrateStepError(step.title, error.what());
        }
        catch (...)
        {
            task->Fail("unknown exception");
            throw PreMigrateStepError(step.title, "unknown exception");
        }
    }
    return parent.IsCancellationRequested() ? PreMigrateStepsOutcome::Cancelled : PreMigrateStepsOutcome::Completed;
}

namespace
{
    /// @brief Renders a key value of a skipped-row line: numbers bare, anything else single-quoted.
    std::string FormatSkippedKeyValue(SqlVariant const& value)
    {
        auto const isNumber =
            std::visit([]<typename T>(T const&) { return std::is_arithmetic_v<T> || std::is_same_v<T, SqlDynamicNumeric>; },
                       value.value);
        if (isNumber)
            return value.ToString();

        auto quoted = std::string { "'" };
        for (auto const character: value.ToString())
        {
            quoted += character;
            if (character == '\'')
                quoted += '\'';
        }
        quoted += '\'';
        return quoted;
    }

    /// @brief Describes the row an `IfNotExists` insert skipped, as one `Skipped existing row:` line.
    ///
    /// The key values are the ones @p bound compared, so a key clipped by truncation is logged as
    /// it was looked up.
    std::string DescribeSkippedRow(SqlInsertDataPlan const& insert,
                                   SqlBoundStatement const& bound,
                                   MigrationTimestamp migration)
    {
        // The key values are the trailing parameters, in key order.
        auto const firstKeyValue = bound.parameters.size() - insert.keyColumns.size();
        auto keyValues = std::string {};
        for (auto const index: std::views::iota(std::size_t { 0 }, insert.keyColumns.size()))
        {
            if (!keyValues.empty())
                keyValues += ", ";
            keyValues += std::format(
                "{}={}", insert.keyColumns[index], FormatSkippedKeyValue(bound.parameters[firstKeyValue + index]));
        }

        auto const table =
            insert.schemaName.empty() ? insert.tableName : std::format("{}.{}", insert.schemaName, insert.tableName);
        return std::format("Skipped existing row: {} {} ({})", migration.value, table, keyValues);
    }
} // namespace

void MigrationManager::ReportSkippedRows(std::vector<std::string> const& skippedRows)
{
    _skippedExistingRowCount += skippedRows.size();
    for (auto const& line: skippedRows)
        Log(line);
}

void MigrationManager::PersistVirtualAppliedMigrations()
{
    // We are crossing into write territory — materialise the history table
    // exactly here, so read-only commands never trigger it. Done
    // unconditionally (not gated on a non-empty overlay) because every write
    // path that calls this also goes on to `dm.CreateExplicit(SchemaMigration{...})`
    // for its own new row, which would fail with "no such table" on a fresh
    // DB without an overlay otherwise. `CreateMigrationHistory` is idempotent
    // and swallows "already exists" errors, so the cost on subsequent writes
    // is a single catch on the SQL driver's table-exists check.
    CreateMigrationHistory();

    if (_virtualAppliedIds.empty())
        return;

    // A copy: the overlay is emptied only after every row is written, so a failure below does not make the
    // rest of its migrations look pending.
    auto const pending = _virtualAppliedIds;

    auto& dm = GetDataMapper();

    // Re-read the rows that are *physically* present so the overlay is filtered
    // against actual database state. This matters when a plugin re-installed
    // an overlay entry that the database already knows about (e.g. running
    // `dbtool migrate` twice on the same legacy DB without restarting), or when an
    // earlier call wrote a part of the rows before it failed.
    auto realApplied = std::vector<MigrationTimestamp> {};
    if (auto const history = ReadMigrationHistory(dm.Connection(), ChosenSchema()))
        std::ranges::transform(*history, std::back_inserter(realApplied), &HistoryEntry::timestamp);

    // Index `_migrations` by timestamp so we can resolve each overlay entry
    // back to a registered migration without an O(N*M) scan.
    auto byTimestamp = std::unordered_map<uint64_t, MigrationBase const*> {};
    byTimestamp.reserve(_migrations.size());
    for (auto const* migration: _migrations)
        byTimestamp.emplace(migration->GetTimestamp().value, migration);

    for (auto const& timestamp: pending)
    {
        if (std::ranges::contains(realApplied, timestamp))
            continue;

        auto const it = byTimestamp.find(timestamp.value);
        if (it == byTimestamp.end())
        {
            // Overlay entry points at a timestamp that no longer matches any
            // registered migration (plugin was unloaded, or a plugin re-issued
            // an old overlay against a manager that has since dropped the
            // migration). Skipping is the right call: there is no checksum or
            // metadata to record, and re-throwing would make the first
            // `migrate` invocation of a stale overlay un-recoverable.
            continue;
        }
        auto const& migration = *it->second;

        auto const checksum = migration.ComputeChecksum();
        dm.CreateExplicit(SchemaMigration {
            .version = migration.GetTimestamp().value,
            .checksum = checksum,
            .applied_at = SqlDateTime::Now(),
            .author = MakeOptionalSqlString128(migration.GetAuthor()),
            .description = MakeOptionalSqlString1024(migration.GetDescription()),
            .execution_duration_ms = std::nullopt,
        });
    }

    // Only what was written: a hook may have added more meanwhile.
    std::erase_if(_virtualAppliedIds,
                  [&](MigrationTimestamp timestamp) { return std::ranges::contains(pending, timestamp); });
}

MigrationManager::MigrationList MigrationManager::GetPending() const
{
    auto const applied = GetAppliedMigrationIds();
    auto pending = MigrationList {};
    for (auto const* migration: _migrations)
        if (!std::ranges::contains(applied, migration->GetTimestamp()))
            pending.push_back(migration);

    try
    {
        return TopoSortPending(std::move(pending), applied);
    }
    catch (...)
    {
        // Fall back to the timestamp-ordered list on a dependency error.
        // The error will surface again when ApplyPendingMigrations/ValidateDependencies is called.
        auto fallback = MigrationList {};
        for (auto const* migration: _migrations)
            if (!std::ranges::contains(applied, migration->GetTimestamp()))
                fallback.push_back(migration);
        return fallback;
    }
}

namespace
{
    /// Dependency graph over the pending migration subset.
    ///
    /// Only edges whose source is also pending are represented. Dependencies already
    /// in the applied set are considered satisfied and are not modeled.
    struct PendingDependencyGraph
    {
        std::unordered_map<uint64_t, size_t> inDegree;
        std::unordered_map<uint64_t, std::vector<uint64_t>> dependents;
        std::unordered_map<uint64_t, MigrationBase const*> pendingByTs;
    };

    [[nodiscard]] bool AnyPendingHasDependencies(MigrationManager::MigrationList const& pending)
    {
        return std::ranges::any_of(pending, [](MigrationBase const* m) { return !m->GetDependencies().empty(); });
    }

    [[nodiscard]] std::unordered_set<uint64_t> ToTimestampSet(std::vector<MigrationTimestamp> const& ids)
    {
        std::unordered_set<uint64_t> result;
        result.reserve(ids.size());
        for (auto const& ts: ids)
            result.insert(ts.value);
        return result;
    }

    [[nodiscard]] std::unordered_set<uint64_t> ToTimestampSet(MigrationManager::MigrationList const& migrations)
    {
        std::unordered_set<uint64_t> result;
        result.reserve(migrations.size());
        for (auto const* migration: migrations)
            result.insert(migration->GetTimestamp().value);
        return result;
    }

    /// Build the dependency graph over the pending subset. Throws if a declared
    /// dependency references an unknown (never-registered) migration.
    [[nodiscard]] PendingDependencyGraph BuildPendingGraph(MigrationManager::MigrationList const& pending,
                                                           std::unordered_set<uint64_t> const& appliedSet,
                                                           std::unordered_set<uint64_t> const& registeredSet)
    {
        PendingDependencyGraph graph;

        for (auto const* migration: pending)
        {
            auto const ts = migration->GetTimestamp().value;
            graph.inDegree[ts] = 0;
            graph.pendingByTs[ts] = migration;
        }

        for (auto const* migration: pending)
        {
            auto const ts = migration->GetTimestamp().value;
            for (auto const& dep: migration->GetDependencies())
            {
                if (appliedSet.contains(dep.value))
                    continue;
                if (!registeredSet.contains(dep.value))
                {
                    throw std::runtime_error(
                        std::format("Migration '{}' (timestamp {}) depends on unknown migration with timestamp {}.",
                                    migration->GetTitle(),
                                    ts,
                                    dep.value));
                }
                graph.dependents[dep.value].push_back(ts);
                ++graph.inDegree[ts];
            }
        }
        return graph;
    }

    [[nodiscard]] std::string FormatCycleError(std::unordered_map<uint64_t, size_t> const& inDegree)
    {
        auto cycleNodes = std::vector<uint64_t> {};
        for (auto const& [ts, deg]: inDegree)
            if (deg != 0)
                cycleNodes.push_back(ts);
        std::ranges::sort(cycleNodes);

        std::string joined;
        for (auto const ts: cycleNodes)
        {
            if (!joined.empty())
                joined += ", ";
            joined += std::to_string(ts);
        }
        return std::format("Dependency cycle detected among pending migrations: {}", joined);
    }

    [[nodiscard]] MigrationManager::MigrationList KahnOrder(PendingDependencyGraph graph, size_t expectedSize)
    {
        auto ready = std::vector<uint64_t> {};
        for (auto const& [ts, deg]: graph.inDegree)
            if (deg == 0)
                ready.push_back(ts);
        std::ranges::sort(ready);

        auto result = MigrationManager::MigrationList {};
        while (!ready.empty())
        {
            auto const ts = ready.front();
            ready.erase(ready.begin());
            result.push_back(graph.pendingByTs[ts]);

            auto const it = graph.dependents.find(ts);
            if (it == graph.dependents.end())
                continue;
            for (auto const& dependent: it->second)
            {
                auto& deg = graph.inDegree[dependent];
                --deg;
                if (deg == 0)
                {
                    auto const pos = std::ranges::lower_bound(ready, dependent);
                    ready.insert(pos, dependent);
                }
            }
        }

        if (result.size() != expectedSize)
            throw std::runtime_error(FormatCycleError(graph.inDegree));

        return result;
    }
} // namespace

MigrationManager::MigrationList MigrationManager::TopoSortPending(MigrationList pending,
                                                                  std::vector<MigrationTimestamp> const& applied) const
{
    if (!AnyPendingHasDependencies(pending))
        return pending;

    auto const appliedSet = ToTimestampSet(applied);
    auto const registeredSet = ToTimestampSet(_migrations);
    auto graph = BuildPendingGraph(pending, appliedSet, registeredSet);

    return KahnOrder(std::move(graph), pending.size());
}

namespace
{
    /// @brief Orders @p migrations so that each comes after those of them it depends on, otherwise by timestamp.
    ///
    /// Dependencies on migrations that are not in the list are left out.
    /// @param migrations The migrations.
    /// @return The ordered migrations.
    /// @throws std::runtime_error when they depend on each other in a cycle.
    [[nodiscard]] MigrationManager::MigrationList InDependencyOrder(MigrationManager::MigrationList const& migrations)
    {
        auto const included = ToTimestampSet(migrations);
        auto outside = std::unordered_set<uint64_t> {};
        for (auto const* migration: migrations)
            for (auto const& dependency: migration->GetDependencies())
                if (!included.contains(dependency.value))
                    outside.insert(dependency.value);
        return KahnOrder(BuildPendingGraph(migrations, outside, included), migrations.size());
    }

    /// @brief Finds an applied migration that stays but needs one that is to be reverted.
    /// @param migrations The registered migrations.
    /// @param applied The timestamps of the applied migrations.
    /// @param reverted The timestamps of the migrations to revert.
    /// @return The migration that stays and the timestamp it needs, if there is one.
    [[nodiscard]] std::optional<std::pair<MigrationBase const*, MigrationTimestamp>> FindDependentLeftBehind(
        MigrationManager::MigrationList const& migrations,
        std::unordered_set<uint64_t> const& applied,
        std::unordered_set<uint64_t> const& reverted)
    {
        for (auto const* migration: migrations)
        {
            auto const timestamp = migration->GetTimestamp().value;
            if (!applied.contains(timestamp) || reverted.contains(timestamp))
                continue;
            for (auto const& dependency: migration->GetDependencies())
                if (reverted.contains(dependency.value))
                    return std::pair { migration, dependency };
        }
        return std::nullopt;
    }

    /// @brief Orders migrations for reverting: each before those it depends on, otherwise the newest first.
    /// @param migrations The registered migrations.
    /// @param timestamps The migrations to revert.
    /// @return The ordered timestamps. One that is not registered comes where its timestamp puts it.
    [[nodiscard]] std::vector<MigrationTimestamp> InRevertOrder(MigrationManager::MigrationList const& migrations,
                                                                std::vector<MigrationTimestamp> timestamps)
    {
        auto registered = MigrationManager::MigrationList {};
        std::ranges::copy_if(migrations, std::back_inserter(registered), [&](MigrationBase const* migration) {
            return std::ranges::contains(timestamps, migration->GetTimestamp());
        });
        auto order = std::vector<MigrationTimestamp> {};
        for (auto const* migration: InDependencyOrder(registered) | std::views::reverse)
            order.push_back(migration->GetTimestamp());

        std::ranges::sort(timestamps, std::greater<> {});
        for (auto const timestamp: timestamps)
            if (!std::ranges::contains(order, timestamp))
                order.insert(std::ranges::find_if(order, [&](MigrationTimestamp other) { return other < timestamp; }),
                             timestamp);
        return order;
    }

    /// @brief The message for a migration found by @ref FindDependentLeftBehind.
    [[nodiscard]] std::string DependentLeftBehindMessage(MigrationBase const& dependent, MigrationTimestamp needed)
    {
        return std::format("Migration {} cannot be reverted: the applied migration {} '{}' depends on it.",
                           needed.value,
                           dependent.GetTimestamp().value,
                           dependent.GetTitle());
    }
} // namespace

void MigrationManager::ValidateDependencies() const
{
    // Delegates to TopoSortPending, which throws on unknown deps or cycles.
    auto const applied = GetAppliedMigrationIds();
    auto pending = MigrationList {};
    for (auto const* migration: _migrations)
        if (!std::ranges::contains(applied, migration->GetTimestamp()))
            pending.push_back(migration);
    (void) TopoSortPending(std::move(pending), applied);
}

void MigrationManager::RegisterRelease(std::string version,
                                       MigrationTimestamp highestTimestamp,
                                       MigrationReleaseOptions options)
{
    // Reject duplicate version strings.
    auto const byVersion = std::ranges::find_if(_releases, [&](MigrationRelease const& r) { return r.version == version; });
    if (byVersion != _releases.end())
    {
        throw std::runtime_error(
            std::format("Duplicate release registration for version '{}' (existing timestamp {}, new timestamp {}).",
                        version,
                        byVersion->highestTimestamp.value,
                        highestTimestamp.value));
    }

    // Reject duplicate timestamps — two releases cannot share the same cut-point.
    auto const byTimestamp =
        std::ranges::find_if(_releases, [&](MigrationRelease const& r) { return r.highestTimestamp == highestTimestamp; });
    if (byTimestamp != _releases.end())
    {
        throw std::runtime_error(std::format("Duplicate release timestamp {}: '{}' conflicts with existing release '{}'.",
                                             highestTimestamp.value,
                                             version,
                                             byTimestamp->version));
    }

    _releases.emplace_back(MigrationRelease {
        .version = std::move(version), .highestTimestamp = highestTimestamp, .requiresBackup = options.requiresBackup });
    std::ranges::sort(_releases, [](MigrationRelease const& a, MigrationRelease const& b) {
        return a.highestTimestamp < b.highestTimestamp;
    });
}

void MigrationManager::RemoveAllReleases()
{
    _releases.clear();
}

std::vector<MigrationRelease> const& MigrationManager::GetAllReleases() const noexcept
{
    return _releases;
}

MigrationRelease const* MigrationManager::FindReleaseByVersion(std::string_view version) const noexcept
{
    auto const it = std::ranges::find_if(_releases, [&](MigrationRelease const& r) { return r.version == version; });
    return it != _releases.end() ? &*it : nullptr;
}

MigrationRelease const* MigrationManager::FindReleaseForTimestamp(MigrationTimestamp timestamp) const noexcept
{
    // _releases is sorted ascending by highestTimestamp. Return the first release whose
    // highestTimestamp covers `timestamp`.
    auto const it = std::ranges::lower_bound(_releases, timestamp, {}, &MigrationRelease::highestTimestamp);
    return it != _releases.end() ? &*it : nullptr;
}

BackupRequirement MigrationManager::BackupRequirementFor(std::span<MigrationTimestamp const> toRun)
{
    auto requirement = BackupRequirement {};
    auto timestamps = std::vector<MigrationTimestamp> { toRun.begin(), toRun.end() };
    std::ranges::sort(timestamps);

    auto const releaseDemands = [this](MigrationTimestamp timestamp) {
        auto const* release = FindReleaseForTimestamp(timestamp);
        return release != nullptr && release->requiresBackup;
    };
    for (auto const& release: _releases)
    {
        auto const touched = std::ranges::any_of(
            timestamps, [&](MigrationTimestamp timestamp) { return FindReleaseForTimestamp(timestamp) == &release; });
        if (release.requiresBackup && touched)
            requirement.reasons.push_back(std::format("release {}", release.version));
    }
    for (auto const timestamp: timestamps)
    {
        auto const* migration = GetMigration(timestamp);
        if (migration != nullptr && migration->RequiresBackup() && !releaseDemands(timestamp))
            requirement.reasons.push_back(std::format("migration {} \"{}\"", timestamp.value, migration->GetTitle()));
    }
    if (!_preMigrateSteps.empty())
    {
        auto& connection = GetDataMapper().Connection();
        for (auto const& step: _preMigrateSteps)
            if (step.options.requiresBackup && step.options.requiresBackup(connection, *this))
                requirement.reasons.push_back(std::format("step \"{}\"", step.title));
    }
    requirement.required = !requirement.reasons.empty();
    if (!requirement.required)
        return requirement;

    auto& dataMapper = GetDataMapper();
    requirement.lastBackup = ReadLatestBackupRecord(dataMapper);
    requirement.satisfied = requirement.lastBackup.has_value()
                            && BackupRecordCovers(*requirement.lastBackup, ReadMigrationHistoryState(dataMapper));
    return requirement;
}

MigrationManager::MigrationList MigrationManager::GetMigrationsForRelease(std::string_view version) const
{
    auto const* target = FindReleaseByVersion(version);
    if (!target)
        return {};

    // Determine the previous release's highestTimestamp as an exclusive lower bound.
    MigrationTimestamp prev { 0 };
    for (auto const& r: _releases)
    {
        if (r.highestTimestamp < target->highestTimestamp && r.highestTimestamp > prev)
            prev = r.highestTimestamp;
    }

    MigrationList result;
    for (auto const* migration: _migrations)
    {
        auto const ts = migration->GetTimestamp();
        if (ts > prev && ts <= target->highestTimestamp)
            result.push_back(migration);
    }
    return result;
}

namespace
{
    /// Represents a parsed SQLite runtime guard extracted from a SQL script's leading sentinel comment.
    ///
    /// The SQLite formatter emits guarded DDL with a marker:
    /// `-- LIGHTWEIGHT_SQLITE_GUARD: <KIND> "<table>" "<column>"\n<DDL>`
    /// This struct captures the parsed shape for runtime presence-check handling.
    struct SqliteGuard
    {
        enum class Kind : uint8_t
        {
            AddColumnIfNotExists,
            DropColumn,
            DropColumnIfExists,
            AddForeignKey,
            DropForeignKey,
            AddCompositeForeignKey,
            AlterColumn,
        };

        Kind kind;
        std::string tableName;
        std::string columnName;
        // Only populated for the kinds that add a foreign key. Empty otherwise.
        std::string referencedTable;
        std::vector<std::string> columns;
        std::vector<std::string> referencedColumns;
        // Set for both kinds of foreign keys when they are not the default: the name and the ON ... clauses.
        std::string constraintName;
        std::string foreignKeyActions;
        // Only populated for Kind::AlterColumn. Empty / false otherwise.
        std::string columnType;
        bool notNull = false;
    };

    [[nodiscard]] std::optional<SqliteGuard::Kind> ParseSqliteGuardKind(std::string_view kindStr)
    {
        if (kindStr == "ADD_COLUMN_IF_NOT_EXISTS")
            return SqliteGuard::Kind::AddColumnIfNotExists;
        if (kindStr == "DROP_COLUMN")
            return SqliteGuard::Kind::DropColumn;
        if (kindStr == "DROP_COLUMN_IF_EXISTS")
            return SqliteGuard::Kind::DropColumnIfExists;
        if (kindStr == "ADD_FOREIGN_KEY")
            return SqliteGuard::Kind::AddForeignKey;
        if (kindStr == "DROP_FOREIGN_KEY")
            return SqliteGuard::Kind::DropForeignKey;
        if (kindStr == "ADD_COMPOSITE_FOREIGN_KEY")
            return SqliteGuard::Kind::AddCompositeForeignKey;
        if (kindStr == "ALTER_COLUMN")
            return SqliteGuard::Kind::AlterColumn;
        return std::nullopt;
    }

    /// Extract @p expectedStrings double-quoted fields from a sentinel directive, starting at
    /// @p searchPos. A doubled `""` inside a field is treated as an escaped quote and decoded to a
    /// single `"`, so identifiers containing a double-quote survive the round-trip (the formatter
    /// escapes them the same way). Returns the decoded field values, or `std::nullopt` if fewer than
    /// @p expectedStrings well-formed fields are present.
    [[nodiscard]] std::optional<std::vector<std::string>> ExtractQuotedStrings(std::string_view directive,
                                                                               size_t searchPos,
                                                                               size_t expectedStrings)
    {
        std::vector<std::string> quoted;
        quoted.reserve(expectedStrings);
        while (quoted.size() < expectedStrings)
        {
            auto const openQuote = directive.find('"', searchPos);
            if (openQuote == std::string_view::npos)
                return std::nullopt;
            std::string value;
            size_t scan = openQuote + 1;
            bool closed = false;
            while (scan < directive.size())
            {
                if (directive[scan] == '"')
                {
                    if (scan + 1 < directive.size() && directive[scan + 1] == '"')
                    {
                        value += '"'; // doubled-quote escape inside the field
                        scan += 2;
                        continue;
                    }
                    closed = true;
                    break;
                }
                value += directive[scan];
                ++scan;
            }
            if (!closed)
                return std::nullopt;
            quoted.push_back(std::move(value));
            searchPos = scan + 1;
        }
        return quoted;
    }

    [[nodiscard]] std::vector<std::string> SplitCommaList(std::string_view list)
    {
        std::vector<std::string> result;
        size_t begin = 0;
        while (begin <= list.size())
        {
            auto const comma = list.find(',', begin);
            auto const end = comma == std::string_view::npos ? list.size() : comma;
            result.emplace_back(list.substr(begin, end - begin));
            if (comma == std::string_view::npos)
                break;
            begin = comma + 1;
        }
        return result;
    }

    [[nodiscard]] SqliteGuard BuildSqliteGuard(SqliteGuard::Kind kind, std::span<std::string const> quoted)
    {
        SqliteGuard guard {
            .kind = kind,
            .tableName = std::string { quoted[0] },
            .columnName = std::string { quoted[1] },
            .referencedTable = {},
            .columns = {},
            .referencedColumns = {},
            .constraintName = {},
            .foreignKeyActions = {},
            .columnType = {},
            .notNull = false,
        };
        if (kind == SqliteGuard::Kind::AddForeignKey)
        {
            guard.columns = { quoted[1] };
            guard.referencedTable = std::string { quoted[2] };
            guard.referencedColumns = { quoted[3] };
        }
        else if (kind == SqliteGuard::Kind::AddCompositeForeignKey)
        {
            guard.columnName.clear(); // scalar field unused for composite kind
            guard.columns = SplitCommaList(quoted[1]);
            guard.referencedTable = std::string { quoted[2] };
            guard.referencedColumns = SplitCommaList(quoted[3]);
        }
        else if (kind == SqliteGuard::Kind::AlterColumn)
        {
            guard.columnType = std::string { quoted[2] };
            guard.notNull = quoted[3] == "NOT NULL";
        }
        if (quoted.size() == 6)
        {
            guard.constraintName = quoted[4];
            guard.foreignKeyActions = quoted[5];
        }
        return guard;
    }

    /// Parse the leading sentinel (if any) from a SQL script.
    ///
    /// @param script The SQL script possibly starting with a `-- LIGHTWEIGHT_SQLITE_GUARD: ...` line.
    /// @return The parsed guard and position after the sentinel line, or std::nullopt if absent.
    [[nodiscard]] std::optional<std::pair<SqliteGuard, size_t>> TryParseSqliteGuard(std::string_view script)
    {
        constexpr auto marker = std::string_view { "-- LIGHTWEIGHT_SQLITE_GUARD:" };
        if (!script.starts_with(marker))
            return std::nullopt;

        auto const newlinePos = script.find('\n');
        if (newlinePos == std::string_view::npos)
            return std::nullopt;

        auto const directive = script.substr(marker.size(), newlinePos - marker.size());

        // Expected form: ` <KIND> "<table>" "<column>"`
        auto const kindStart = directive.find_first_not_of(' ');
        if (kindStart == std::string_view::npos)
            return std::nullopt;
        auto const kindEnd = directive.find(' ', kindStart);
        if (kindEnd == std::string_view::npos)
            return std::nullopt;

        auto const kind = ParseSqliteGuardKind(directive.substr(kindStart, kindEnd - kindStart));
        if (!kind)
            return std::nullopt;

        // Parse N quoted identifiers after the kind keyword. Single-column kinds take
        // exactly 2 quoted args (table, column); AddForeignKey takes 4 (adds referenced
        // table, referenced column); AddCompositeForeignKey also takes 4 but the 2nd
        // and 4th are comma-joined column lists split by the consumer; AlterColumn takes
        // 4 (adds the new column type and the NULL/NOT NULL token).
        // A foreign key with a name or actions of its own has two more: the name and the clauses.
        bool const isForeignKey =
            *kind == SqliteGuard::Kind::AddForeignKey || *kind == SqliteGuard::Kind::AddCompositeForeignKey;
        size_t const expectedStrings = isForeignKey || *kind == SqliteGuard::Kind::AlterColumn ? 4 : 2;
        auto quoted = isForeignKey ? ExtractQuotedStrings(directive, kindEnd, expectedStrings + 2) : std::nullopt;
        if (!quoted)
            quoted = ExtractQuotedStrings(directive, kindEnd, expectedStrings);
        if (!quoted)
            return std::nullopt;

        return std::pair { BuildSqliteGuard(*kind, *quoted), newlinePos + 1 };
    }

    /// Check whether a column exists on a SQLite table via pragma_table_info().
    ///
    /// Delegates query construction to @ref SQLiteQueryFormatter::BuildColumnExistsQuery so the
    /// sentinel-emitting formatter and the runtime check share a single SQL definition.
    [[nodiscard]] bool SqliteColumnExists(SqlConnection& connection, std::string_view tableName, std::string_view columnName)
    {
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(SQLiteQueryFormatter::BuildColumnExistsQuery(tableName, columnName));
        if (!cursor.FetchRow())
            return false;
        return cursor.GetColumn<int64_t>(1) > 0;
    }

    /// @brief Escape a value for embedding inside a single-quoted SQL string literal (doubles `'`).
    /// @param value The raw value (e.g. a table name) to embed.
    /// @return The escaped text, to be placed between the surrounding single quotes.
    [[nodiscard]] std::string EscapeSqlStringLiteral(std::string_view value)
    {
        std::string out;
        out.reserve(value.size());
        for (auto const ch: value)
        {
            out += ch;
            if (ch == '\'')
                out += '\'';
        }
        return out;
    }

    /// What `sqlite_schema` holds of a table.
    struct SqliteTableDefinition
    {
        std::string name;      ///< The name as the table was created with; SQLite finds it in any case.
        std::string createSql; ///< The stored `CREATE TABLE` statement.
    };

    /// Fetch the stored name and `CREATE TABLE` SQL of a SQLite table, whose name may be written in another case.
    [[nodiscard]] SqliteTableDefinition FetchSqliteTableDefinition(SqlStatement& stmt, std::string_view tableName)
    {
        auto cursor = stmt.ExecuteDirect(
            std::format(R"(SELECT name, sql FROM sqlite_schema WHERE type='table' AND name='{}' COLLATE NOCASE)",
                        EscapeSqlStringLiteral(tableName)));
        if (!cursor.FetchRow())
            throw std::runtime_error(std::format("SQLite rebuild: table '{}' not found in sqlite_schema", tableName));
        auto name = Lightweight::detail::GetTextColumn(cursor, 1);
        return { .name = std::move(name), .createSql = Lightweight::detail::GetTextColumn(cursor, 2) };
    }

    /// Fetch the insertable column names of a SQLite table in declared order.
    ///
    /// Uses `table_xinfo` so generated columns can be excluded: its `hidden` flag is 0 for an ordinary
    /// column, 1 for a hidden column, and 2/3 for VIRTUAL/STORED generated columns. Only ordinary
    /// columns may appear in an `INSERT`, so the rebuild's data-copy column list must skip the rest.
    [[nodiscard]] std::vector<std::string> FetchSqliteColumnNames(SqlStatement& stmt, std::string_view tableName)
    {
        auto cursor =
            stmt.ExecuteDirect(std::format("PRAGMA table_xinfo({})", SqlQueryFormatter::QuoteIdentifier(tableName)));
        std::vector<std::string> columns;
        while (cursor.FetchRow())
            // table_xinfo columns: 1=cid 2=name 3=type 4=notnull 5=dflt_value 6=pk 7=hidden.
            if (cursor.GetColumn<int64_t>(7) == 0) // ordinary (insertable) column
                columns.push_back(Lightweight::detail::GetTextColumn(cursor, 2));
        return columns;
    }

    /// @brief Fetch the DDL of explicitly-created indexes and triggers attached to a SQLite table.
    ///
    /// These live in their own `sqlite_schema` rows and are destroyed by `DROP TABLE`, so a table
    /// rebuild must re-create them afterwards. Auto-indexes that back inline `UNIQUE` / `PRIMARY KEY`
    /// constraints have a NULL `sql` and are excluded — SQLite recreates those with the table itself.
    /// @param stmt A statement bound to the connection being rebuilt.
    /// @param tableName The table whose dependent objects to collect.
    /// @return The `CREATE INDEX` / `CREATE TRIGGER` statements in `sqlite_schema` order.
    [[nodiscard]] std::vector<std::string> FetchSqliteDependentObjectsSql(SqlStatement& stmt, std::string_view tableName)
    {
        auto cursor = stmt.ExecuteDirect(std::format(
            R"(SELECT sql FROM sqlite_schema WHERE tbl_name = '{}' COLLATE NOCASE AND type IN ('index', 'trigger') AND sql IS NOT NULL)",
            EscapeSqlStringLiteral(tableName)));
        std::vector<std::string> dependentObjectsSql;
        while (cursor.FetchRow())
            dependentObjectsSql.push_back(Lightweight::detail::GetTextColumn(cursor, 1));
        return dependentObjectsSql;
    }

    /// @brief The highest key `AUTOINCREMENT` has given out in a SQLite table.
    /// @return The key, or nothing when the table does not keep one.
    [[nodiscard]] std::optional<int64_t> FetchSqliteSequence(SqlStatement& stmt, std::string_view tableName)
    {
        // SQLite makes the table with the first AUTOINCREMENT column.
        {
            auto cursor = stmt.ExecuteDirect("SELECT COUNT(*) FROM sqlite_schema WHERE name = 'sqlite_sequence'");
            if (!cursor.FetchRow() || cursor.GetColumn<int64_t>(1) == 0)
                return std::nullopt;
        }
        auto cursor = stmt.ExecuteDirect(
            std::format("SELECT seq FROM sqlite_sequence WHERE name = '{}'", EscapeSqlStringLiteral(tableName)));
        if (!cursor.FetchRow())
            return std::nullopt;
        return cursor.GetNullableColumn<int64_t>(1);
    }

    /// @brief Reads a SQLite pragma that is on or off.
    [[nodiscard]] bool IsSqlitePragmaOn(SqlConnection& connection, std::string_view pragma)
    {
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(std::format("PRAGMA {}", pragma));
        return cursor.FetchRow() && cursor.GetColumn<int64_t>(1) != 0;
    }

    /// @brief Switches a SQLite pragma on or off.
    void SetSqlitePragma(SqlConnection& connection, std::string_view pragma, bool on)
    {
        auto stmt = SqlStatement { connection };
        (void) stmt.ExecuteDirect(std::format("PRAGMA {} = {}", pragma, on ? "ON" : "OFF"));
    }

    /// @brief Restores a SQLite pragma from a destructor: a failure is logged, never thrown.
    void RestoreSqlitePragma(SqlConnection& connection, std::string_view pragma, bool on) noexcept
    {
        try
        {
            SetSqlitePragma(connection, pragma, on);
        }
        catch (std::exception const& error)
        {
            ::Lightweight::detail::ReportToLogger([&](SqlLogger& logger) {
                logger.OnWarning(std::format("Failed to restore PRAGMA {}: {}", pragma, error.what()));
            });
        }
    }

    /// @brief Switches `PRAGMA legacy_alter_table` on for the life of the object, so that renaming a table neither
    /// checks nor rewrites the rest of the schema.
    class SqliteLegacyAlterTable
    {
      public:
        /// @param connection The SQLite connection.
        explicit SqliteLegacyAlterTable(SqlConnection& connection):
            _connection { connection },
            _wasOn { IsSqlitePragmaOn(connection, Pragma) }
        {
            if (!_wasOn)
                SetSqlitePragma(connection, Pragma, true);
        }

        ~SqliteLegacyAlterTable()
        {
            if (!_wasOn)
                RestoreSqlitePragma(_connection, Pragma, false);
        }

        SqliteLegacyAlterTable(SqliteLegacyAlterTable const&) = delete;
        SqliteLegacyAlterTable& operator=(SqliteLegacyAlterTable const&) = delete;
        SqliteLegacyAlterTable(SqliteLegacyAlterTable&&) = delete;
        SqliteLegacyAlterTable& operator=(SqliteLegacyAlterTable&&) = delete;

      private:
        static constexpr std::string_view Pragma = "legacy_alter_table";
        SqlConnection& _connection;
        bool _wasOn;
    };

    /// @brief Whether @p c separates tokens.
    [[nodiscard]] constexpr bool IsSqlSpace(char c) noexcept
    {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
    }

    /// @brief Decode an identifier token into its raw name.
    /// @param token The identifier as written, quoted or not.
    /// @return The name.
    [[nodiscard]] std::string UnquoteSqlIdentifier(std::string_view token)
    {
        if (token.size() < 2 || ClosingQuote(token.front()) == 0)
            return std::string { token };
        auto const close = ClosingQuote(token.front());
        auto const inner = token.substr(1, token.size() - 2);
        auto out = std::string {};
        size_t k = 0;
        while (k < inner.size())
        {
            out += inner[k];
            k += inner[k] == close && k + 1 < inner.size() && inner[k + 1] == close ? 2U : 1U;
        }
        return out;
    }

    /// Advance past a `(...)` group starting at the first `(` at or after `from`.
    /// Quoted texts and comments are skipped whole so a `)` within one cannot unbalance the depth count.
    /// Returns the index just past the matching close paren, or `std::string::npos`
    /// if the text is malformed.
    [[nodiscard]] size_t SkipMatchingParens(std::string_view s, size_t from)
    {
        int depth = 0;
        size_t scan = from;
        while (scan < s.size())
        {
            if (auto const next = SkipOpaque(s, scan); next != scan)
            {
                scan = next;
                continue;
            }
            if (s[scan] == '(')
                ++depth;
            else if (s[scan] == ')' && --depth == 0)
                return scan + 1;
            ++scan;
        }
        return std::string_view::npos;
    }

    /// @brief Find the next whitespace-delimited token in @p s starting at @p from, treating
    /// parenthesised groups and quoted texts as opaque (so commas, parens, quotes, and keywords inside
    /// them are never split out) and comments as whitespace.
    /// @param s The text being tokenised.
    /// @param from Index to start scanning from.
    /// @return The token's `[start, end)` range; an empty range `{s.size(), s.size()}` when none remains.
    [[nodiscard]] std::pair<size_t, size_t> NextSqlToken(std::string_view s, size_t from)
    {
        size_t i = from;
        while (i < s.size())
        {
            if (IsSqlSpace(s[i]))
                ++i;
            else if (auto const next = SkipComment(s, i); next != i)
                i = next;
            else
                break;
        }
        if (i >= s.size())
            return { s.size(), s.size() };
        size_t const start = i;
        while (i < s.size() && !IsSqlSpace(s[i]) && SkipComment(s, i) == i)
        {
            if (s[i] == '(')
            {
                auto const end = SkipMatchingParens(s, i);
                i = end == std::string_view::npos ? s.size() : end;
            }
            else if (auto const next = SkipQuoted(s, i); next != i)
                i = next;
            else
                ++i;
        }
        return { start, i };
    }

    /// @brief ASCII case-insensitive string equality.
    [[nodiscard]] bool IEqualsAscii(std::string_view a, std::string_view b) noexcept
    {
        return ::Lightweight::detail::EqualsIgnoreAsciiCase(a, b);
    }

    /// @brief Whether @p text contains @p keyword as a standalone ASCII case-insensitive token.
    /// Unlike a substring search this only matches a real SQL token: @ref NextSqlToken treats
    /// parenthesised groups, string literals, and quoted identifiers as opaque, so the keyword is
    /// never matched inside a `DEFAULT 'value'`, a `CHECK(...)` expression, or an identifier.
    /// @param text The text to search.
    /// @param keyword The keyword to look for.
    /// @return True iff @p keyword occurs in @p text as a token, ignoring ASCII letter case.
    [[nodiscard]] bool ContainsTokenAscii(std::string_view text, std::string_view keyword)
    {
        size_t scan = 0;
        while (true)
        {
            auto const [start, end] = NextSqlToken(text, scan);
            if (start == end)
                return false;
            if (IEqualsAscii(text.substr(start, end - start), keyword))
                return true;
            scan = end;
        }
    }

    /// @brief One token of a clause and where it is.
    struct SqlToken
    {
        size_t begin; ///< Index of its first character.
        size_t end;   ///< Index just past it.
        /// What precedes a parenthesis attached to it, `CHECK` of `CHECK(...)`; the whole token if there is none
        /// or it is quoted.
        std::string_view word;
    };

    /// @brief Splits @p s between @p from and @p to into tokens.
    ///
    /// In a clause of a column list a name and its parenthesised list are often written without a space,
    /// `"P"("id")`. They stay one token here; @ref SqlToken::word is the part before the parenthesis.
    [[nodiscard]] std::vector<SqlToken> TokenizeSql(std::string_view s, size_t from, size_t to)
    {
        auto tokens = std::vector<SqlToken> {};
        auto const text = s.substr(0, to);
        auto scan = from;
        while (true)
        {
            auto const [begin, end] = NextSqlToken(text, scan);
            if (begin == end)
                return tokens;
            auto const token = text.substr(begin, end - begin);
            auto const quoted = SkipQuoted(token, 0);
            tokens.push_back({ .begin = begin,
                               .end = end,
                               .word = quoted != 0 ? token.substr(0, quoted) : token.substr(0, token.find('(')) });
            scan = end;
        }
    }

    /// @brief Find the byte offset of the column-list opening parenthesis in a `CREATE TABLE` statement.
    /// Scans top-level text only, skipping quoted texts and comments, so a `(` inside one is never mistaken
    /// for the column-list opener.
    /// @param createSql The stored `CREATE TABLE` text.
    /// @return The index of the `(` that opens the column list, or `std::string::npos` if none exists.
    [[nodiscard]] size_t FindColumnListOpen(std::string_view createSql) noexcept
    {
        size_t pos = 0;
        while (pos < createSql.size())
        {
            if (auto const next = SkipOpaque(createSql, pos); next != pos)
                pos = next;
            else if (createSql[pos] == '(')
                return pos;
            else
                ++pos;
        }
        return std::string::npos;
    }

    /// @brief One entry of a column list: a column definition or a table constraint.
    struct ColumnListEntry
    {
        size_t begin; ///< Index just past the `(` or `,` before it.
        size_t end;   ///< Index of the `,` or `)` after it.
    };

    /// @brief Splits the column list of a `CREATE TABLE` statement at its top-level commas.
    /// @param createSql The stored `CREATE TABLE` text.
    /// @return The entries, in order.
    /// @throws std::runtime_error when the statement has no complete column list.
    [[nodiscard]] std::vector<ColumnListEntry> SplitColumnList(std::string_view createSql)
    {
        auto const listOpen = FindColumnListOpen(createSql);
        if (listOpen == std::string_view::npos)
            throw std::runtime_error("SQLite rebuild: no column list found in CREATE TABLE");
        auto entries = std::vector<ColumnListEntry> {};
        auto begin = listOpen + 1;
        auto pos = begin;
        while (pos < createSql.size())
        {
            if (auto const next = SkipOpaque(createSql, pos); next != pos)
            {
                pos = next;
                continue;
            }
            if (createSql[pos] == '(')
            {
                pos = std::min(SkipMatchingParens(createSql, pos), createSql.size());
                continue;
            }
            if (createSql[pos] == ',' || createSql[pos] == ')')
            {
                entries.push_back({ .begin = begin, .end = pos });
                if (createSql[pos] == ')')
                    return entries;
                begin = pos + 1;
            }
            ++pos;
        }
        throw std::runtime_error("SQLite rebuild: the column list of CREATE TABLE is not closed");
    }

    /// @brief Adds a table constraint at the end of the column list of a `CREATE TABLE` statement.
    [[nodiscard]] std::string AppendTableConstraint(std::string createSql, std::string_view constraint)
    {
        // On a line of its own: a comment may end the last entry.
        createSql.insert(SplitColumnList(createSql).back().end, std::format("\n, {}", constraint));
        return createSql;
    }

    /// @brief The names in a parenthesised list, `("a", b)`.
    [[nodiscard]] std::vector<std::string> NamesInParens(std::string_view list)
    {
        auto names = std::vector<std::string> {};
        for (auto const& entry: SplitColumnList(list))
            for (auto const& token: TokenizeSql(list, entry.begin, entry.end) | std::views::take(1))
                names.push_back(UnquoteSqlIdentifier(token.word));
        return names;
    }

    /// @brief Whether @p entry is a table constraint rather than a column definition.
    [[nodiscard]] bool IsTableConstraint(std::span<SqlToken const> tokens) noexcept
    {
        constexpr auto Keywords = std::array<std::string_view, 5> { "CONSTRAINT", "PRIMARY", "UNIQUE", "CHECK", "FOREIGN" };
        return !tokens.empty()
               && std::ranges::any_of(Keywords, [&](std::string_view word) { return IEqualsAscii(tokens[0].word, word); });
    }

    /// @brief The index of the token after a `REFERENCES` clause.
    ///
    /// `REFERENCES table [(columns)] [ON DELETE|UPDATE action]... [MATCH name] [[NOT] DEFERRABLE [INITIALLY ...]]`
    /// @param tokens The tokens.
    /// @param index The index of `REFERENCES`.
    [[nodiscard]] size_t SkipReferencesClause(std::span<SqlToken const> tokens, size_t index)
    {
        auto const is = [&](size_t at, std::string_view word) {
            return at < tokens.size() && IEqualsAscii(tokens[at].word, word);
        };
        index += 2; // REFERENCES and the table, with the columns when they are attached to it
        if (index < tokens.size() && tokens[index].word.empty())
            ++index; // the columns, after a space
        while (index < tokens.size())
        {
            if (is(index, "ON"))
                // SET NULL, SET DEFAULT and NO ACTION have two words, CASCADE and RESTRICT one.
                index += is(index + 2, "SET") || is(index + 2, "NO") ? 4 : 3;
            else if (is(index, "MATCH") || is(index, "INITIALLY"))
                index += 2;
            else if (is(index, "NOT") && is(index + 1, "DEFERRABLE"))
                index += 2;
            else if (is(index, "DEFERRABLE"))
                ++index;
            else
                break;
        }
        return std::min(index, tokens.size());
    }

    /// A foreign key in a `CREATE TABLE` statement: where it is, and whether its name is the one looked for.
    struct ForeignKeyClause
    {
        size_t begin {};
        size_t end {};
        bool hasCanonicalName {};
    };

    /// @brief The name that `CONSTRAINT name` gives to the clause that starts at token @p at; empty without one.
    [[nodiscard]] std::string ConstraintNameBefore(std::vector<SqlToken> const& tokens, size_t at)
    {
        if (at < 2 || !IEqualsAscii(tokens[at - 2].word, "CONSTRAINT"))
            return {};
        return UnquoteSqlIdentifier(tokens[at - 1].word);
    }

    /// @brief The foreign key that a table constraint is, when it is the one of @p columnName.
    /// @param createSql The stored `CREATE TABLE` text.
    /// @param tokens The tokens of the constraint.
    /// @param columnName The column of the key.
    /// @param fkName The canonical name of the constraint, by which a key of several columns is found.
    /// @return Whether the key has that name, without its place; nothing for any other constraint.
    [[nodiscard]] std::optional<ForeignKeyClause> ForeignKeyOfTable(std::string_view createSql,
                                                                    std::vector<SqlToken> const& tokens,
                                                                    std::string_view columnName,
                                                                    std::string_view fkName)
    {
        auto const foreign =
            std::ranges::find_if(tokens, [](SqlToken const& token) { return IEqualsAscii(token.word, "FOREIGN"); });
        if (foreign == tokens.end())
            return std::nullopt;
        auto const at = static_cast<size_t>(foreign - tokens.begin());
        auto const listOpen = createSql.find('(', tokens.at(at + 1).begin);
        auto const listEnd = SkipMatchingParens(createSql, listOpen);
        if (listOpen == std::string_view::npos || listEnd == std::string_view::npos)
            return std::nullopt;
        auto const columns = NamesInParens(createSql.substr(listOpen, listEnd - listOpen));
        auto const canonical = IEqualsAscii(ConstraintNameBefore(tokens, at), fkName);
        if (columns.size() == 1 ? !IEqualsAscii(columns.front(), columnName) : !canonical)
            return std::nullopt;
        return ForeignKeyClause { .begin = {}, .end = {}, .hasCanonicalName = canonical };
    }

    /// @brief The `REFERENCES` clause in the definition of a column.
    /// @param tokens The tokens of the definition.
    /// @param fkName The canonical name of the constraint.
    /// @return The clause; nothing when the column refers to no other.
    [[nodiscard]] std::optional<ForeignKeyClause> ForeignKeyOfColumn(std::vector<SqlToken> const& tokens,
                                                                     std::string_view fkName)
    {
        auto const references =
            std::ranges::find_if(tokens, [](SqlToken const& token) { return IEqualsAscii(token.word, "REFERENCES"); });
        if (references == tokens.end())
            return std::nullopt;
        auto const at = static_cast<size_t>(references - tokens.begin());
        auto const name = ConstraintNameBefore(tokens, at);
        return ForeignKeyClause { .begin = tokens[name.empty() ? at : at - 2].begin,
                                  .end = tokens[SkipReferencesClause(tokens, at) - 1].end,
                                  .hasCanonicalName = IEqualsAscii(name, fkName) };
    }

    /// @brief Removes the foreign key of @p columnName from a `CREATE TABLE` statement.
    ///
    /// The key is found by its column, because the name of its constraint is that of the table and column when it
    /// was made. A key of several columns is found by its name.
    /// @param createSql The stored `CREATE TABLE` text.
    /// @param tableName The table, for the message.
    /// @param columnName The column of the key.
    /// @param fkName The canonical name of the constraint.
    /// @return The statement without the key.
    /// @throws std::runtime_error when there is no such key.
    [[nodiscard]] std::string RemoveForeignKey(std::string createSql,
                                               std::string_view tableName,
                                               std::string_view columnName,
                                               std::string_view fkName)
    {
        auto candidates = std::vector<ForeignKeyClause> {};
        auto const entries = SplitColumnList(createSql);
        for (auto const index: std::views::iota(size_t { 0 }, entries.size()))
        {
            auto const& entry = entries[index];
            auto const tokens = TokenizeSql(createSql, entry.begin, entry.end);
            auto clause = std::optional<ForeignKeyClause> {};
            if (IsTableConstraint(tokens))
            {
                clause = ForeignKeyOfTable(createSql, tokens, columnName, fkName);
                // The whole entry goes, actions included, with the comma before it.
                if (clause)
                {
                    clause->begin = index == 0 ? entry.begin : entry.begin - 1;
                    clause->end = entry.end;
                }
            }
            else if (!tokens.empty() && IEqualsAscii(UnquoteSqlIdentifier(tokens.front().word), columnName))
                clause = ForeignKeyOfColumn(tokens, fkName);
            if (clause)
                candidates.push_back(*clause);
        }
        if (candidates.empty())
            throw std::runtime_error(
                std::format("SQLite rebuild: cannot locate FK for '{}.{}' in CREATE TABLE", tableName, columnName));

        auto const named = std::ranges::find(candidates, true, &ForeignKeyClause::hasCanonicalName);
        auto const& clause = named != candidates.end() ? *named : candidates.front();
        createSql.erase(clause.begin, clause.end - clause.begin);
        return createSql;
    }

    /// @brief The `UNIQUE` clause in the definition of a column: where it is, its name and `ON CONFLICT` included.
    /// @param tokens The tokens of the definition.
    /// @return The clause; nothing when the column has none.
    [[nodiscard]] std::optional<std::pair<size_t, size_t>> UniqueClauseOfColumn(std::vector<SqlToken> const& tokens)
    {
        auto const unique =
            std::ranges::find_if(tokens, [](SqlToken const& token) { return IEqualsAscii(token.word, "UNIQUE"); });
        if (unique == tokens.end())
            return std::nullopt;
        auto const at = static_cast<size_t>(unique - tokens.begin());
        auto const first = ConstraintNameBefore(tokens, at).empty() ? at : at - 2;
        auto const hasConflictClause = at + 3 < tokens.size() && IEqualsAscii(tokens[at + 1].word, "ON")
                                       && IEqualsAscii(tokens[at + 2].word, "CONFLICT");
        return std::pair { tokens[first].begin, tokens[hasConflictClause ? at + 3 : at].end };
    }

    /// @brief Whether a table constraint is a `UNIQUE` over columns of which @p columnName is one.
    /// @param createSql The stored `CREATE TABLE` text.
    /// @param tokens The tokens of the constraint.
    /// @param columnName The column.
    [[nodiscard]] bool IsUniqueConstraintOver(std::string_view createSql,
                                              std::vector<SqlToken> const& tokens,
                                              std::string_view columnName)
    {
        auto const isNamed = IEqualsAscii(tokens.front().word, "CONSTRAINT");
        auto const at = isNamed ? size_t { 2 } : size_t { 0 };
        if (at >= tokens.size() || !IEqualsAscii(tokens[at].word, "UNIQUE"))
            return false;
        auto const listOpen = createSql.find('(', tokens[at].begin);
        auto const listEnd = SkipMatchingParens(createSql, listOpen);
        if (listOpen == std::string_view::npos || listEnd == std::string_view::npos)
            return false;
        return std::ranges::any_of(NamesInParens(createSql.substr(listOpen, listEnd - listOpen)),
                                   [&](std::string_view name) { return IEqualsAscii(name, columnName); });
    }

    /// @brief Removes the `UNIQUE` constraints that @p columnName is part of from a `CREATE TABLE` statement.
    /// @param createSql The stored `CREATE TABLE` text.
    /// @param columnName The column.
    /// @return The statement without them.
    [[nodiscard]] std::string RemoveUniqueConstraints(std::string createSql, std::string_view columnName)
    {
        // From the last one on, so that the places of those before it stay right.
        for (auto const& entry: SplitColumnList(createSql) | std::views::reverse)
        {
            auto const tokens = TokenizeSql(createSql, entry.begin, entry.end);
            if (tokens.empty())
                continue;
            if (IsTableConstraint(tokens))
            {
                // The whole entry goes, with the comma before it.
                if (IsUniqueConstraintOver(createSql, tokens, columnName))
                    createSql.erase(entry.begin - 1, entry.end - entry.begin + 1);
            }
            else if (IEqualsAscii(UnquoteSqlIdentifier(tokens.front().word), columnName))
            {
                if (auto const clause = UniqueClauseOfColumn(tokens))
                    createSql.erase(clause->first, clause->second - clause->first);
            }
        }
        return createSql;
    }

    /// Rebuild a SQLite table while transforming its stored `CREATE TABLE` SQL.
    ///
    /// The table rebuild follows the SQLite-recommended recipe:
    ///   1. Build a modified `CREATE TABLE` pointing at a temp-named table.
    ///   2. Copy data: `INSERT INTO tmp SELECT cols FROM orig`.
    ///   3. `DROP TABLE orig`.
    ///   4. `ALTER TABLE tmp RENAME TO orig`.
    ///
    /// The caller supplies `transformCreateSql` which receives the original SQL (with the
    /// table name already substituted for the temp name) and returns the final CREATE TABLE
    /// text. Explicitly-created indexes and triggers are captured beforehand and re-created
    /// afterwards. The migration transaction covers every step for atomicity.
    ///
    /// Views and the triggers of other tables may name the table, so SQLite's check of the whole schema on
    /// `RENAME` is switched off for the rebuild: it would not find the table those name. The highest key that
    /// `AUTOINCREMENT` has given out is carried over, so keys of deleted rows are not given out again.
    ///
    /// Foreign-key enforcement is NOT toggled here: SQLite only honours `PRAGMA foreign_keys`
    /// outside a transaction, and migrations run inside one. The migration runner switches enforcement
    /// off before it opens the transaction: with enforcement on, the `DROP TABLE` can fire cascade
    /// actions or leave another table's FK dangling.
    void RebuildSqliteTable(SqlConnection& connection, std::string_view requestedTableName, auto&& transformCreateSql)
    {
        auto stmt = SqlStatement { connection };
        // The rebuilt table keeps the name the way it was created.
        auto const [tableName, originalSql] = FetchSqliteTableDefinition(stmt, requestedTableName);
        auto const columns = FetchSqliteColumnNames(stmt, tableName);
        if (columns.empty())
            throw std::runtime_error(std::format("SQLite rebuild: table '{}' has no columns", tableName));

        // Capture indexes/triggers before the drop destroys them; they are re-created after RENAME.
        auto const dependentObjectsSql = FetchSqliteDependentObjectsSql(stmt, tableName);

        std::string const tmpName = tableName + "__lw_rebuild";

        // Substitute the temp name for the table name, which is the last token before the column list, however
        // it is quoted.
        auto const quotedName = SqlQueryFormatter::QuoteIdentifier(tableName);
        auto const declaration = TokenizeSql(originalSql, 0, FindColumnListOpen(originalSql));
        if (declaration.size() < 3)
            throw std::runtime_error(std::format("SQLite rebuild: '{}' has no plain CREATE TABLE statement", tableName));
        auto withTmpName = originalSql;
        withTmpName.replace(declaration.back().begin,
                            declaration.back().end - declaration.back().begin,
                            SqlQueryFormatter::QuoteIdentifier(tmpName) + ' ');

        auto const newSql = transformCreateSql(std::move(withTmpName));

        auto exec = [&](std::string const& sql, std::string_view step) {
            try
            {
                (void) stmt.ExecuteDirect(sql);
            }
            catch (SqlException const& ex)
            {
                auto const& info = ex.info();
                throw SqlException(SqlErrorInfo {
                    .nativeErrorCode = info.nativeErrorCode,
                    .sqlState = info.sqlState,
                    .message = std::format(
                        "SQLite rebuild of '{}' failed at {}: {}\n  SQL: {}", tableName, step, info.message, sql),
                });
            }
        };

        auto const legacyAlterTable = SqliteLegacyAlterTable { connection };
        auto const sequence = FetchSqliteSequence(stmt, tableName);

        // Clear any leftover temp table from a previously-failed rebuild so the CREATE can't collide.
        exec(std::format("DROP TABLE IF EXISTS {}", SqlQueryFormatter::QuoteIdentifier(tmpName)), "DROP stale tmp");
        exec(newSql, "CREATE TABLE (tmp)");

        std::string columnList;
        for (auto const& column: columns)
        {
            if (!columnList.empty())
                columnList += ", ";
            SqlQueryFormatter::AppendQuotedIdentifier(columnList, column);
        }
        exec(std::format("INSERT INTO {} ({}) SELECT {} FROM {}",
                         SqlQueryFormatter::QuoteIdentifier(tmpName),
                         columnList,
                         columnList,
                         quotedName),
             "INSERT SELECT");
        exec(std::format("DROP TABLE {}", quotedName), "DROP TABLE");
        exec(std::format("ALTER TABLE {} RENAME TO {}", SqlQueryFormatter::QuoteIdentifier(tmpName), quotedName),
             "ALTER TABLE RENAME");
        if (sequence)
        {
            exec(std::format("DELETE FROM sqlite_sequence WHERE name = '{}'", EscapeSqlStringLiteral(tableName)),
                 "restore AUTOINCREMENT");
            exec(std::format("INSERT INTO sqlite_sequence (name, seq) VALUES ('{}', {})",
                             EscapeSqlStringLiteral(tableName),
                             *sequence),
                 "restore AUTOINCREMENT");
        }

        // Re-create the indexes and triggers dropped with the original table. Their stored DDL
        // names the table by its (now restored) original name, so it applies unchanged.
        for (auto const& dependentObjectSql: dependentObjectsSql)
            exec(dependentObjectSql, "recreate dependent object");
    }

    /// Rebuild a SQLite table to add a new foreign key constraint of one or more columns.
    ///
    /// The constraint name is shared with the CREATE TABLE path
    /// (`SqlQueryFormatter::BuildForeignKeyConstraintName`) so DROP lookups remain consistent.
    void SqliteRebuildAddForeignKey(SqlConnection& connection, SqliteGuard const& guard)
    {
        auto const joinQuoted = [](std::vector<std::string> const& names) {
            std::string out;
            for (auto const& name: names)
            {
                if (!out.empty())
                    out += ", ";
                SqlQueryFormatter::AppendQuotedIdentifier(out, name);
            }
            return out;
        };
        auto const fkName = guard.constraintName.empty()
                                ? SqlQueryFormatter::BuildForeignKeyConstraintName(guard.tableName, guard.columns)
                                : guard.constraintName;
        auto const fk = std::format("CONSTRAINT {} FOREIGN KEY ({}) REFERENCES {}({}){}",
                                    SqlQueryFormatter::QuoteIdentifier(fkName),
                                    joinQuoted(guard.columns),
                                    SqlQueryFormatter::QuoteIdentifier(guard.referencedTable),
                                    joinQuoted(guard.referencedColumns),
                                    guard.foreignKeyActions);

        RebuildSqliteTable(connection, guard.tableName, [&](std::string createSql) {
            return AppendTableConstraint(std::move(createSql), fk);
        });
    }

    /// Rebuild a SQLite table to drop a foreign key constraint.
    void SqliteRebuildDropForeignKey(SqlConnection& connection, SqliteGuard const& guard)
    {
        auto const fkName = SqlQueryFormatter::BuildForeignKeyConstraintName(
            guard.tableName, std::array { std::string_view { guard.columnName } });
        RebuildSqliteTable(connection, guard.tableName, [&](std::string createSql) {
            return RemoveForeignKey(std::move(createSql), guard.tableName, guard.columnName, fkName);
        });
    }

    /// @brief Drop the nullability keywords (`NOT NULL`, standalone `NULL`) from a column's inline
    /// constraint list so a fresh nullability can be applied. A `NULL` that belongs to a
    /// `DEFAULT NULL` clause is normally preserved; when @p makingNotNull is set the now contradictory
    /// default is dropped as well, in all three spellings: `DEFAULT NULL`, `DEFAULT (NULL)`, and the
    /// space-less `DEFAULT(NULL)` (which the tokeniser collapses into a single token). Parenthesised
    /// groups (`CHECK(...)`), single-quoted string literals, and double-quoted identifiers are treated
    /// as opaque so commas, quotes, and keywords inside them are never misread.
    /// @param constraints The inline constraint text following a column's type token.
    /// @param makingNotNull Whether the column is being changed to `NOT NULL`.
    /// @return The constraint text with the nullability keywords removed.
    ///
    /// @note SQLite necessarily reconstructs the whole column here, so it normalises a contradictory
    /// `DEFAULT NULL` away. The in-place `ALTER COLUMN` emitted for PostgreSQL / SQL Server leaves the
    /// existing default untouched; that cross-dialect difference is intentional — only SQLite has to
    /// re-render the column definition from scratch.
    [[nodiscard]] std::string StripNullabilityKeywords(std::string_view constraints, bool makingNotNull)
    {
        std::vector<std::string_view> tokens; // views into `constraints` — no per-token allocation
        size_t scan = 0;
        while (true)
        {
            auto const [start, end] = NextSqlToken(constraints, scan);
            if (start == end)
                break;
            tokens.push_back(constraints.substr(start, end - start));
            scan = end;
        }

        auto const isNullToken = [](std::string_view tok) {
            return IEqualsAscii(tok, "NULL") || IEqualsAscii(tok, "(NULL)");
        };
        // A `DEFAULT(NULL)` written without a space is collapsed into one token by NextSqlToken.
        auto const isDefaultNullToken = [](std::string_view tok) {
            return IEqualsAscii(tok, "DEFAULT(NULL)");
        };

        std::vector<std::string_view> kept;
        kept.reserve(tokens.size());
        size_t t = 0;
        while (t < tokens.size())
        {
            if (IEqualsAscii(tokens[t], "NOT") && t + 1 < tokens.size() && IEqualsAscii(tokens[t + 1], "NULL"))
            {
                t += 2; // skip `NOT NULL`
                continue;
            }
            if (makingNotNull && IEqualsAscii(tokens[t], "DEFAULT") && t + 1 < tokens.size() && isNullToken(tokens[t + 1]))
            {
                t += 2; // a NULL default contradicts NOT NULL — drop the whole `DEFAULT NULL` clause
                continue;
            }
            if (makingNotNull && isDefaultNullToken(tokens[t]))
            {
                ++t; // same, for the space-less `DEFAULT(NULL)` spelling
                continue;
            }
            if (IEqualsAscii(tokens[t], "NULL") && (kept.empty() || !IEqualsAscii(kept.back(), "DEFAULT")))
            {
                ++t;
                continue;
            }
            kept.push_back(tokens[t]);
            ++t;
        }

        std::string out;
        for (auto const& token: kept)
        {
            if (!out.empty())
                out += ' ';
            out += token;
        }
        return out;
    }

    /// @brief Where the parts of a column definition are in a `CREATE TABLE` statement.
    struct ColumnDefinition
    {
        size_t afterName; ///< Index just past the column's name.
        size_t typeEnd;   ///< Index just past its type, equal to @ref afterName when it has none.
        size_t end;       ///< Index of the `,` or `)` after the definition.
    };

    /// @brief Locate a column's definition as a top-level entry of a `CREATE TABLE` column list.
    ///
    /// Walking the list keeps the match off a `CHECK("name" > 0)`, a `REFERENCES "T"("name")`, or a
    /// `DEFAULT '... "name" ...'` that merely mentions the name.
    /// @param createSql The stored `CREATE TABLE` text.
    /// @param columnName The column to locate.
    /// @return The definition, or nothing when the table has no such column.
    [[nodiscard]] std::optional<ColumnDefinition> LocateColumnDefinition(std::string_view createSql,
                                                                         std::string_view columnName)
    {
        // A type may have several words (`DOUBLE PRECISION`), or be missing. These words end it.
        constexpr auto ConstraintKeywords =
            std::array<std::string_view, 11> { "CONSTRAINT", "PRIMARY", "NOT",        "NULL",      "UNIQUE", "CHECK",
                                               "DEFAULT",    "COLLATE", "REFERENCES", "GENERATED", "AS" };
        for (auto const& entry: SplitColumnList(createSql))
        {
            auto const tokens = TokenizeSql(createSql, entry.begin, entry.end);
            if (tokens.empty() || IsTableConstraint(tokens)
                || !IEqualsAscii(UnquoteSqlIdentifier(tokens.front().word), columnName))
                continue;
            auto const afterName = tokens.front().begin + tokens.front().word.size();
            auto typeEnd = std::max(afterName, tokens.front().end);
            for (auto const& token: tokens | std::views::drop(1))
            {
                if (std::ranges::any_of(ConstraintKeywords,
                                        [&](std::string_view word) { return IEqualsAscii(token.word, word); }))
                    break;
                typeEnd = token.end;
            }
            return ColumnDefinition { .afterName = afterName, .typeEnd = typeEnd, .end = entry.end };
        }
        return std::nullopt;
    }

    /// Rewrite a single column's type and nullability inside a stored `CREATE TABLE` statement,
    /// preserving the column's other inline constraints (PRIMARY KEY, UNIQUE, DEFAULT, …) and
    /// every other column verbatim. Backs the SQLite `AlterColumn` table rebuild.
    ///
    /// @param createSql The stored `CREATE TABLE` text (temp-table-named by the rebuild helper).
    /// @param columnName The column to alter.
    /// @param newType The new column type (already formatted, e.g. `TEXT` or `VARCHAR(200)`).
    /// @param notNull Whether the column should become `NOT NULL`.
    /// @return The transformed `CREATE TABLE` text.
    [[nodiscard]] std::string RewriteSqliteColumnDefinition(std::string createSql,
                                                            std::string_view columnName,
                                                            std::string_view newType,
                                                            bool notNull)
    {
        // We deliberately rewrite the stored DDL as text rather than reconstruct the column from PRAGMA
        // metadata: PRAGMA cannot faithfully round-trip CHECK / COLLATE / generated-column / inline-FK
        // clauses, all of which this text surgery preserves verbatim.
        auto const definition = LocateColumnDefinition(createSql, columnName);
        if (!definition)
            throw std::runtime_error(std::format(R"(SQLite rebuild: column "{}" not found in CREATE TABLE)", columnName));
        auto const [afterName, typeEnd, defEnd] = *definition;
        auto const rest =
            StripNullabilityKeywords(std::string_view { createSql }.substr(typeEnd, defEnd - typeEnd), notNull);

        // SQLite only allows `AUTOINCREMENT` on an `INTEGER PRIMARY KEY` column. Changing such a column
        // to any other type would emit DDL SQLite rejects mid-rebuild, so fail early with a clear,
        // actionable message. The check is token-based so it is not fooled by the text `AUTOINCREMENT`
        // appearing inside a DEFAULT literal or an identifier.
        if (!IEqualsAscii(newType, "INTEGER") && ContainsTokenAscii(rest, "AUTOINCREMENT"))
            throw std::runtime_error(std::format(R"(SQLite rebuild: cannot change AUTOINCREMENT column "{}" to type "{}" )"
                                                 R"((AUTOINCREMENT requires INTEGER PRIMARY KEY))",
                                                 columnName,
                                                 newType));

        // Reassemble ` <newType> [NOT NULL] <surviving constraints>` in place of the old definition
        // body. `afterName` sits at the end of the name, so a single leading space is included.
        std::string rebuilt = " ";
        rebuilt += newType;
        if (notNull)
            rebuilt += " NOT NULL";
        if (!rest.empty())
        {
            rebuilt += ' ';
            rebuilt += rest;
        }

        createSql.replace(afterName, defEnd - afterName, rebuilt);
        return createSql;
    }

    /// Rebuild a SQLite table to change a column's type and/or nullability.
    ///
    /// SQLite has no `ALTER TABLE … ALTER COLUMN`, so the executor recreates the table from its
    /// stored `CREATE TABLE` definition with the one column's type/nullability rewritten, then
    /// copies the data across. Other columns, constraints, indexes, and triggers are preserved
    /// (indexes/triggers via @ref RebuildSqliteTable's capture-and-recreate step).
    void SqliteRebuildAlterColumn(SqlConnection& connection, SqliteGuard const& guard)
    {
        RebuildSqliteTable(connection, guard.tableName, [&](std::string createSql) {
            return RewriteSqliteColumnDefinition(std::move(createSql), guard.columnName, guard.columnType, guard.notNull);
        });
    }

    /// @brief The foreign-key violations of a SQLite database: how many rows of a table refer to a missing row
    /// of another one, by the names of the two.
    using SqliteForeignKeyViolations = std::map<std::pair<std::string, std::string>, std::size_t>;

    /// @brief Collects the foreign-key violations of a SQLite database.
    [[nodiscard]] SqliteForeignKeyViolations ReadSqliteForeignKeyViolations(SqlConnection& connection)
    {
        auto violations = SqliteForeignKeyViolations {};
        auto stmt = SqlStatement { connection };
        // Columns: 1=table 2=rowid 3=parent 4=fkid.
        auto cursor = stmt.ExecuteDirect("PRAGMA foreign_key_check");
        while (cursor.FetchRow())
        {
            auto child = Lightweight::detail::GetTextColumn(cursor, 1);
            auto parent = Lightweight::detail::GetTextColumn(cursor, 3);
            ++violations[{ std::move(child), std::move(parent) }];
        }
        return violations;
    }

    /// @brief RAII helper that disables SQLite foreign-key enforcement while tables are rebuilt,
    /// then restores it. A table rebuild's `DROP TABLE` would otherwise fire cascade actions or leave
    /// another table's foreign key dangling when enforcement is on.
    ///
    /// SQLite only honours `PRAGMA foreign_keys` *outside* a transaction, and migrations run inside one,
    /// so the toggle must bracket the transaction: construct this before the `SqlTransaction` and let it
    /// outlive it (locals are destroyed in reverse order). It is a no-op on non-SQLite backends and when
    /// enforcement is already off (the SQLite default), so the common case is untouched.
    ///
    /// What enforcement would have refused meanwhile, @ref CheckForeignKeys finds before the commit.
    class SqliteForeignKeysGuard
    {
      public:
        /// @param connection The connection whose foreign-key enforcement to toggle.
        /// @param rebuildsTables Whether the work ahead rebuilds tables; if not, enforcement stays as it is.
        /// @param isChecked Whether CheckForeignKeys() will be called; finding what is violated already reads every table.
        explicit SqliteForeignKeysGuard(SqlConnection& connection, bool rebuildsTables = true, bool isChecked = true):
            _connection { connection }
        {
            if (!rebuildsTables || !connection.RequiresTableRebuildForSchemaChange())
                return;
            if (!IsSqlitePragmaOn(connection, Pragma))
                return;
            if (isChecked)
                _violationsBefore = ReadSqliteForeignKeyViolations(connection);
            SetSqlitePragma(connection, Pragma, false);
            _restore = true;
        }

        ~SqliteForeignKeysGuard()
        {
            if (_restore)
                RestoreSqlitePragma(_connection, Pragma, true);
        }

        /// @brief Fails when the work left rows that refer to missing ones. Call it before the commit.
        /// @param droppedTables Tables that were dropped although others refer to them (`DropTableCascade`).
        /// @throws std::runtime_error naming the tables.
        void CheckForeignKeys(std::span<std::string const> droppedTables = {}) const
        {
            if (!_restore)
                return;
            for (auto const& [tables, count]: ReadSqliteForeignKeyViolations(_connection))
            {
                auto const& child = tables.first;
                auto const& parent = tables.second;
                if (std::ranges::any_of(droppedTables, [&](std::string_view name) { return IEqualsAscii(name, parent); }))
                    continue;
                // Those that were there before are not the fault of this migration.
                auto const before = _violationsBefore.find(tables);
                if (before != _violationsBefore.end() && before->second >= count)
                    continue;
                throw std::runtime_error(
                    std::format("foreign key check failed: {} row(s) of table '{}' refer to rows missing in table '{}'",
                                count,
                                child,
                                parent));
            }
        }

        SqliteForeignKeysGuard(SqliteForeignKeysGuard const&) = delete;
        SqliteForeignKeysGuard& operator=(SqliteForeignKeysGuard const&) = delete;
        SqliteForeignKeysGuard(SqliteForeignKeysGuard&&) = delete;
        SqliteForeignKeysGuard& operator=(SqliteForeignKeysGuard&&) = delete;

      private:
        static constexpr std::string_view Pragma = "foreign_keys";
        SqlConnection& _connection;
        SqliteForeignKeyViolations _violationsBefore;
        bool _restore = false;
    };

    /// @brief The tables that @p plan drops although others may refer to them.
    [[nodiscard]] std::vector<std::string> CascadeDroppedTables(SqlMigrationPlan const& plan)
    {
        auto tables = std::vector<std::string> {};
        for (auto const& step: plan.steps)
            if (auto const* drop = std::get_if<SqlDropTablePlan>(&step); drop && drop->cascade)
                tables.push_back(drop->tableName);
        return tables;
    }

    /// @brief Whether a step of @p plan needs SQLite's foreign-key enforcement to be off: it rebuilds a table, or
    /// it drops one together with the keys that refer to it.
    [[nodiscard]] bool NeedsForeignKeysOff(SqlMigrationPlan const& plan)
    {
        using namespace SqlAlterTableCommands;
        auto const rebuilds = [](SqlAlterTableCommand const& command) {
            return std::holds_alternative<AlterColumn>(command) || std::holds_alternative<AddForeignKey>(command)
                   || std::holds_alternative<AddCompositeForeignKey>(command)
                   || std::holds_alternative<DropForeignKey>(command)
                   // These do when the column has a UNIQUE constraint.
                   || std::holds_alternative<DropColumn>(command) || std::holds_alternative<DropColumnIfExists>(command);
        };
        return std::ranges::any_of(plan.steps, [&](SqlMigrationPlanElement const& step) {
            return std::visit(
                ::Lightweight::detail::overloaded {
                    [&](SqlAlterTablePlan const& alter) { return std::ranges::any_of(alter.commands, rebuilds); },
                    [](SqlDropTablePlan const& drop) { return drop.cascade; },
                    [](SqlRawSqlPlan const& raw) { return TryParseSqliteGuard(raw.sql).has_value(); },
                    [](auto const&) { return false; },
                },
                step);
        });
    }

    /// @brief The indexes of a SQLite table that a column is part of.
    /// @param stmt A statement on the connection to migrate.
    /// @param tableName The table.
    /// @param columnName The column.
    /// @param origin Which ones, as `pragma_index_list` names it: `c` for `CREATE INDEX`, `u` for a `UNIQUE` clause.
    /// @return Their names.
    [[nodiscard]] std::vector<std::string> SqliteIndexesOfColumn(SqlStatement& stmt,
                                                                 std::string_view tableName,
                                                                 std::string_view columnName,
                                                                 char origin)
    {
        auto indexes = std::vector<std::string> {};
        auto cursor = stmt.ExecuteDirect(
            std::format("SELECT DISTINCT i.name FROM pragma_index_list('{}') AS i, pragma_index_info(i.name) AS c "
                        "WHERE i.origin = '{}' AND c.name = '{}' COLLATE NOCASE",
                        EscapeSqlStringLiteral(tableName),
                        origin,
                        EscapeSqlStringLiteral(columnName)));
        while (cursor.FetchRow())
            indexes.push_back(Lightweight::detail::GetTextColumn(cursor, 1));
        return indexes;
    }

    /// @brief Drops the indexes and `UNIQUE` constraints that a column is part of, as SQLite refuses to drop the column
    /// otherwise.
    ///
    /// A `UNIQUE` clause can only go with a rebuild of the table. The index of a `PRIMARY KEY` stays.
    /// @param stmt A statement on the connection to migrate.
    /// @param tableName The table.
    /// @param columnName The column about to be dropped.
    void DropSqliteIndexesOfColumn(SqlStatement& stmt, std::string_view tableName, std::string_view columnName)
    {
        if (!SqliteIndexesOfColumn(stmt, tableName, columnName, 'u').empty())
            RebuildSqliteTable(stmt.Connection(), tableName, [&](std::string createSql) {
                return RemoveUniqueConstraints(std::move(createSql), columnName);
            });
        for (auto const& index: SqliteIndexesOfColumn(stmt, tableName, columnName, 'c'))
            stmt.ExecuteDirect(std::format("DROP INDEX {}", SqlQueryFormatter::QuoteIdentifier(index)))
                .ConsumePendingResults();
    }

    /// Execute a SQL script that may be prefixed with a SQLite runtime-guard sentinel.
    ///
    /// If the script carries a guard, perform the presence check first and skip the DDL
    /// body when the guard condition is already satisfied (or unsatisfied for DROP).
    /// Otherwise execute the script directly. Every result of the script is checked, so an error
    /// that a later statement of a batch reports fails the migration.
    void ExecuteScriptRespectingSqliteGuards(SqlStatement& stmt, SqlConnection& connection, std::string_view script)
    {
        // A migration changes the schema the pooled query plans were derived from, so drop them — on
        // the way *out*, including the exception path. Clearing up front would miss every handle the
        // script's own statements (the SQLite table-rebuild helpers below, in particular) hand back to
        // the pool while the DDL runs, all of which carry a plan for the pre-migration schema.
        auto const dropCachedQueryPlans =
            ::Lightweight::detail::Finally([&connection] { connection.ClearPreparedStatementCache(); });

        auto const parsed = TryParseSqliteGuard(script);
        if (!parsed || !connection.RequiresTableRebuildForSchemaChange())
        {
            stmt.ExecuteDirect(script).ConsumePendingResults();
            return;
        }

        auto const& guard = parsed->first;
        auto const bodyStart = parsed->second;
        auto const body = script.substr(bodyStart);

        switch (guard.kind)
        {
            case SqliteGuard::Kind::AddColumnIfNotExists:
                if (!SqliteColumnExists(connection, guard.tableName, guard.columnName))
                    stmt.ExecuteDirect(body).ConsumePendingResults();
                return;
            case SqliteGuard::Kind::DropColumn:
                DropSqliteIndexesOfColumn(stmt, guard.tableName, guard.columnName);
                stmt.ExecuteDirect(body).ConsumePendingResults();
                return;
            case SqliteGuard::Kind::DropColumnIfExists:
                if (SqliteColumnExists(connection, guard.tableName, guard.columnName))
                {
                    DropSqliteIndexesOfColumn(stmt, guard.tableName, guard.columnName);
                    stmt.ExecuteDirect(body).ConsumePendingResults();
                }
                return;
            case SqliteGuard::Kind::AddForeignKey:
                SqliteRebuildAddForeignKey(connection, guard);
                return;
            case SqliteGuard::Kind::DropForeignKey:
                SqliteRebuildDropForeignKey(connection, guard);
                return;
            case SqliteGuard::Kind::AddCompositeForeignKey:
                SqliteRebuildAddForeignKey(connection, guard);
                return;
            case SqliteGuard::Kind::AlterColumn:
                SqliteRebuildAlterColumn(connection, guard);
                return;
        }
    }

    /// @brief Executes one rendered script of a step: as @p bound with its parameters bound when
    /// the step has a bound form, otherwise @p script as it is.
    /// @return The number of rows the bound statement affected, or nothing for a literal script.
    std::optional<std::size_t> ExecuteMigrationScript(SqlStatement& stmt,
                                                      SqlConnection& connection,
                                                      std::string_view script,
                                                      std::optional<SqlBoundStatement> const& bound)
    {
        if (!bound)
        {
            ExecuteScriptRespectingSqliteGuards(stmt, connection, script);
            return std::nullopt;
        }
        stmt.Prepare(bound->sql);
        auto cursor = stmt.ExecuteWithVariants(bound->parameters);
        auto const insertedRows = cursor.NumRowsAffected();
        cursor.ConsumePendingResults();
        return insertedRows;
    }

    /// @brief Makes the session report affected-row counts when @p plan has an `IfNotExists`
    /// insert, whose skip is read from that count.
    void ReportRowCountsFor(SqlStatement& stmt, SqlMigrationPlan const& plan)
    {
        auto const statement = stmt.Connection().QueryFormatter().ReportRowCountsStatement();
        auto const hasConditionalInsert = std::ranges::any_of(plan.steps, [](SqlMigrationPlanElement const& step) {
            auto const* insert = std::get_if<SqlInsertDataPlan>(&step);
            return insert && !insert->keyColumns.empty();
        });
        if (!statement.empty() && hasConditionalInsert)
            (void) stmt.ExecuteDirect(statement);
    }

    /// @brief Runs @p render, naming @p migration in a plan validation error it throws.
    template <typename Render>
    decltype(auto) RenderForMigration(MigrationBase const& migration, Render&& render)
    {
        try
        {
            return std::forward<Render>(render)();
        }
        catch (std::invalid_argument const& error)
        {
            throw std::invalid_argument(
                std::format("Migration {} '{}': {}", migration.GetTimestamp().value, migration.GetTitle(), error.what()));
        }
    }

    /// @brief The names of the objects of a table, each with its columns, as a catalog query lists them.
    struct CatalogEntry
    {
        std::string name;
        std::vector<std::string> columns {};
        std::string referencedTable {};                ///< Foreign keys only.
        std::vector<std::string> referencedColumns {}; ///< Foreign keys only; empty when the clause names none.
        bool referencesSameSchema = true;              ///< Foreign keys only.
    };

    /// @brief Finds the indexes and foreign keys that a migration names only by table and column.
    ///
    /// Their names are made from the names of the table and column when they were created, and stay when these are
    /// renamed. So the names in the database, not the canonical ones, decide which one a command means, and whether
    /// a key is there already.
    class CatalogNameResolver
    {
      public:
        /// @param connection The connection to the database.
        explicit CatalogNameResolver(SqlConnection& connection):
            _connection { connection }
        {
        }

        /// @brief Fills in the names of the objects @p command is about.
        /// @param schema The schema of the table.
        /// @param table The table.
        /// @param command The command.
        /// @return Whether the command must be executed: false when there is nothing to do.
        [[nodiscard]] bool Resolve(std::string_view schema, std::string_view table, SqlAlterTableCommand& command)
        {
            using namespace SqlAlterTableCommands;
            return std::visit(
                ::Lightweight::detail::overloaded {
                    [&](DropIndex& drop) { return ResolveIndex(schema, table, drop.columnName, drop.indexName, true); },
                    [&](DropIndexIfExists& drop) {
                        return ResolveIndex(schema, table, drop.columnName, drop.indexName, false);
                    },
                    [&](DropForeignKey& drop) { return ResolveDroppedKey(schema, table, drop); },
                    [&](AddForeignKey& add) { return ResolveAddedKey(schema, table, add); },
                    [](auto&) { return true; },
                },
                command);
        }

      private:
        /// The entries of the query, whose rows name an object, one of its columns and more.
        [[nodiscard]] std::vector<CatalogEntry> Read(std::string const& query, bool foreignKeys)
        {
            auto entries = std::vector<CatalogEntry> {};
            if (query.empty())
                return entries;
            auto stmt = SqlStatement { _connection };
            auto cursor = stmt.ExecuteDirect(query);
            while (cursor.FetchRow())
            {
                auto const text = [&](SqlColumnIndex column) {
                    return ::Lightweight::detail::GetTextColumn(cursor, column);
                };
                auto name = text(1);
                if (entries.empty() || entries.back().name != name)
                    entries.push_back({ .name = std::move(name) });
                auto& entry = entries.back();
                entry.columns.push_back(text(2));
                if (!foreignKeys)
                    continue;
                entry.referencedTable = text(3);
                if (auto referenced = text(4); !referenced.empty())
                    entry.referencedColumns.push_back(std::move(referenced));
                entry.referencesSameSchema = cursor.GetColumn<int>(5) != 0;
            }
            return entries;
        }

        [[nodiscard]] bool SameName(std::string_view a, std::string_view b) const
        {
            return _connection.QueryFormatter().IdentifiersAreCaseInsensitive() ? IEqualsAscii(a, b) : a == b;
        }

        [[nodiscard]] bool IsKeyOf(CatalogEntry const& entry, std::string_view column) const
        {
            return entry.columns.size() == 1 && SameName(entry.columns.front(), column);
        }

        [[nodiscard]] bool ResolveIndex(
            std::string_view schema, std::string_view table, std::string_view column, std::string& name, bool required)
        {
            if (!name.empty())
                return true;
            auto const query = _connection.QueryFormatter().IndexColumnsQuery(schema, table);
            if (query.empty())
                return true;
            auto const indexes = Read(query, false);
            auto const canonical = SqlQueryFormatter::IndexName(
                _connection.QueryFormatter().SupportsSchemas() ? schema : std::string_view {}, table, column);

            auto const named = std::ranges::find_if(indexes, [&](auto const& e) { return SameName(e.name, canonical); });
            auto const covers = [&](CatalogEntry const& entry) {
                return std::ranges::any_of(entry.columns, [&](auto const& c) { return SameName(c, column); });
            };
            if (named != indexes.end() && covers(*named))
                return true;
            // An index that AddIndex or CreateTable gave to the column when it or the table had another name. Any
            // other index was made under a name of its own, by which it is dropped.
            // PostgreSQL has cut a long name of an index that was created before IndexName() shortened it.
            auto const uncut = schema.empty() ? std::format("{}_{}_index", table, column)
                                              : std::format("{}_{}_{}_index", schema, table, column);
            auto const isGeneratedName = [&](std::string_view indexName) {
                return indexName.ends_with("_index")
                       || (indexName.size() == SqlQueryFormatter::MaxConstraintNameLength && uncut.starts_with(indexName));
            };
            auto const renamed = std::ranges::find_if(
                indexes, [&](auto const& entry) { return IsKeyOf(entry, column) && isGeneratedName(entry.name); });
            if (renamed != indexes.end())
            {
                name = renamed->name;
                return true;
            }
            if (named == indexes.end())
                return true; // The statement reports the missing index, or accepts that there is none.
            if (required)
                throw std::runtime_error(std::format(
                    "There is no index on column '{}' of table '{}' to drop: '{}' is an index on another column.",
                    column,
                    table,
                    canonical));
            return false;
        }

        [[nodiscard]] bool ResolveDroppedKey(std::string_view schema,
                                             std::string_view table,
                                             SqlAlterTableCommands::DropForeignKey& drop)
        {
            // SQLite reports no constraint names; the rebuild finds the clause by its column.
            if (!drop.constraintName.empty() || _connection.RequiresTableRebuildForSchemaChange())
                return true;
            auto const keys = Read(_connection.QueryFormatter().ForeignKeyColumnsQuery(schema, table), true);
            auto const canonical =
                SqlQueryFormatter::BuildForeignKeyConstraintName(table, std::array { std::string_view { drop.columnName } });
            auto const named = std::ranges::find_if(keys, [&](auto const& e) { return SameName(e.name, canonical); });
            // The canonical name may also be that of a key of several columns, "a" and "b" for the column "a_b".
            if (named != keys.end() && (named->columns.size() > 1 || IsKeyOf(*named, drop.columnName)))
                return true;
            auto const byColumn =
                std::ranges::find_if(keys, [&](auto const& entry) { return IsKeyOf(entry, drop.columnName); });
            if (byColumn != keys.end())
                drop.constraintName = byColumn->name;
            else if (named != keys.end())
                throw std::runtime_error(std::format(
                    "There is no foreign key on column '{}' of table '{}' to drop: '{}' is one on another column.",
                    drop.columnName,
                    table,
                    canonical));
            return true;
        }

        [[nodiscard]] bool ResolveAddedKey(std::string_view schema,
                                           std::string_view table,
                                           SqlAlterTableCommands::AddForeignKey& add)
        {
            auto const& formatter = _connection.QueryFormatter();
            auto const keys = Read(formatter.ForeignKeyColumnsQuery(schema, table), true);
            auto const isThere = std::ranges::any_of(keys, [&](CatalogEntry const& entry) {
                return IsKeyOf(entry, add.columnName) && entry.referencesSameSchema
                       && SameName(entry.referencedTable, add.referencedColumn.tableName)
                       && (entry.referencedColumns.empty()
                           || SameName(entry.referencedColumns.front(), add.referencedColumn.columnName));
            });
            if (isThere)
                return false; // Applying a migration again must be a no-op.
            if (!add.constraintName.empty())
                return true;

            auto const canonical =
                SqlQueryFormatter::BuildForeignKeyConstraintName(table, std::array { std::string_view { add.columnName } });
            auto name = canonical;
            auto number = 2;
            while (IsConstraintNameInUse(schema, table, name))
                name = SqlQueryFormatter::ShortenConstraintName(std::format("{}_{}", canonical, number++));
            if (name != canonical)
                add.constraintName = std::move(name);
            return true;
        }

        [[nodiscard]] bool IsConstraintNameInUse(std::string_view schema, std::string_view table, std::string_view name)
        {
            auto const query = _connection.QueryFormatter().ConstraintNameUseQuery(schema, table, name);
            if (query.empty())
                return false;
            return SqlStatement { _connection }.ExecuteDirectScalar<int64_t>(query).value_or(0) != 0;
        }

        SqlConnection& _connection;
    };

    /// @brief Executes the steps of one migration on a connection.
    ///
    /// The commands of an `ALTER TABLE` step run one by one, each with the names of the constraint or index it is
    /// about looked up in the catalog.
    /// @param connection The connection, in the transaction of the migration.
    /// @param migration The migration, for messages.
    /// @param plan Its steps.
    /// @param context The render context.
    /// @param operation Whether the migration is applied or reverted.
    /// @return The lines about rows that conditional inserts skipped.
    std::vector<std::string> ExecuteMigrationPlan(SqlConnection& connection,
                                                  MigrationBase const& migration,
                                                  SqlMigrationPlan const& plan,
                                                  MigrationRenderContext& context,
                                                  MigrationException::Operation operation)
    {
        auto stmt = SqlStatement { connection };
        auto skippedRows = std::vector<std::string> {};
        ReportRowCountsFor(stmt, plan);

        auto const executeStep = [&](std::size_t stepIndex, SqlMigrationPlanElement const& step) {
            auto const sqlScripts =
                RenderForMigration(migration, [&] { return ToSql(connection.QueryFormatter(), step, context); });
            auto const bound =
                RenderForMigration(migration, [&] { return ToBoundSql(connection.QueryFormatter(), step, context); });
            for (auto const& sqlScript: sqlScripts)
            {
                try
                {
                    if (ExecuteMigrationScript(stmt, connection, sqlScript, bound) == std::size_t { 0 } && bound)
                        skippedRows.push_back(
                            DescribeSkippedRow(std::get<SqlInsertDataPlan>(step), *bound, migration.GetTimestamp()));
                }
                catch (SqlException const& ex)
                {
                    throw MigrationException(operation,
                                             migration.GetTimestamp(),
                                             std::string { migration.GetTitle() },
                                             stepIndex,
                                             sqlScript,
                                             ex.info());
                }
            }
        };

        auto resolver = CatalogNameResolver { connection };
        for (auto const stepIndex: std::views::iota(std::size_t { 0 }, plan.steps.size()))
        {
            auto const& step = plan.steps[stepIndex];
            auto const* alter = std::get_if<SqlAlterTablePlan>(&step);
            if (!alter)
            {
                executeStep(stepIndex, step);
                continue;
            }
            auto const adapted = std::get<SqlAlterTablePlan>(
                ::Lightweight::detail::AdaptMigrationStep(connection.QueryFormatter(), context, step));
            for (auto command: adapted.commands)
                if (resolver.Resolve(adapted.schemaName, adapted.tableName, command))
                    executeStep(stepIndex,
                                SqlAlterTablePlan { .schemaName = adapted.schemaName,
                                                    .tableName = adapted.tableName,
                                                    .commands = { std::move(command) } });
        }
        return skippedRows;
    }
} // namespace

void MigrationManager::AddMissingHistoryColumns()
{
    // Releases up to v0.20260303 made the table without these columns.
    auto& connection = GetDataMapper().Connection();
    auto const commands = std::vector<SqlAlterTableCommand> {
        SqlAlterTableCommands::AddColumnIfNotExists { .columnName = "author",
                                                      .columnType = SqlColumnTypeDefinitionOf<SqlString<128>> },
        SqlAlterTableCommands::AddColumnIfNotExists { .columnName = "description",
                                                      .columnType = SqlColumnTypeDefinitionOf<SqlString<1024>> },
        SqlAlterTableCommands::AddColumnIfNotExists { .columnName = "execution_duration_ms",
                                                      .columnType = SqlColumnTypeDefinitionOf<uint64_t> },
    };
    auto stmt = SqlStatement { connection };
    for (auto const& script: connection.QueryFormatter().AlterTable({}, SchemaMigration::TableName, commands))
        ExecuteScriptRespectingSqliteGuards(stmt, connection, script);
}

namespace
{
    /// @brief Maps the SQL-Server / ANSI-style data type names emitted by
    /// `INFORMATION_SCHEMA.COLUMNS` (`DATA_TYPE` column) to a `ColumnWidth`. Returns
    /// `value=0` for non-character types so the caller can skip them.
    ///
    /// `varchar`/`char` are byte-counted (server budget is in bytes), `nvarchar`/`nchar`
    /// are character-counted. `INFORMATION_SCHEMA.CHARACTER_MAXIMUM_LENGTH` already
    /// reports chars for the N-prefixed types and bytes for the others, so the value
    /// passes through unchanged — only the unit varies.
    [[nodiscard]] MigrationRenderContext::ColumnWidth CharacterWidthFromDataType(std::string_view dataType,
                                                                                 std::size_t maxLength) noexcept
    {
        using Unit = MigrationRenderContext::WidthUnit;
        if (dataType == "nvarchar" || dataType == "nchar")
            return { .value = maxLength, .unit = Unit::Characters };
        if (dataType == "varchar" || dataType == "char")
            return { .value = maxLength, .unit = Unit::Bytes };
        // PostgreSQL's INFORMATION_SCHEMA reports the SQL-standard type names, and its
        // length semantics are characters (PostgreSQL enforces VARCHAR(n) as n characters).
        if (dataType == "character varying" || dataType == "character")
            return { .value = maxLength, .unit = Unit::Characters };
        return { .value = 0, .unit = Unit::Characters };
    }

    /// @brief Maps an `INFORMATION_SCHEMA.DATA_TYPE` to the narrow/wide text type the
    /// `fk-match-referenced-text` compat flag compares against. Only SQL Server reports
    /// these four names; other DBMSes yield nullopt, which disables the adaptation.
    [[nodiscard]] std::optional<SqlColumnTypeDefinition> TextTypeFromDataType(std::string_view dataType, std::size_t length)
    {
        using namespace SqlColumnTypeDefinitions;
        if (dataType == "char")
            return Char { length };
        if (dataType == "nchar")
            return NChar { length };
        if (dataType == "varchar")
            return Varchar { .size = length };
        if (dataType == "nvarchar")
            return NVarchar { .size = length };
        return std::nullopt;
    }

    /// @brief Builds a lazy `widthLookup` callback that resolves missing widths via
    /// `INFORMATION_SCHEMA.COLUMNS` against the supplied connection. The callback is
    /// safe to invoke many times — every (schema, table) is queried at most once per
    /// run thanks to `MigrationRenderContext::lookupAttempted`.
    ///
    /// Errors (e.g. INFORMATION_SCHEMA missing on SQLite, table not yet created) are
    /// swallowed: the render path already treats a missing width as "don't truncate",
    /// which is the same behaviour we want when the lookup fails for any reason.
    auto MakeWidthLookup(SqlConnection& connection)
    {
        return [&connection](MigrationRenderContext& ctx, std::string_view schema, std::string_view table) {
            auto const& formatter = connection.QueryFormatter();
            // Without a schema, the one the name refers to here: another one may have a table of that name.
            auto const schemaExpression =
                schema.empty() ? formatter.SchemaOfTableExpression(table) : formatter.StringLiteral(schema);
            if (schemaExpression.empty())
                return; // SQLite has no INFORMATION_SCHEMA, and does not limit the length of a text.
            auto const sql = std::format("SELECT COLUMN_NAME, DATA_TYPE, CHARACTER_MAXIMUM_LENGTH, IS_NULLABLE "
                                         "FROM INFORMATION_SCHEMA.COLUMNS WHERE TABLE_SCHEMA = {} AND TABLE_NAME = {}",
                                         schemaExpression,
                                         formatter.StringLiteral(table));

            auto stmt = SqlStatement { connection };
            try
            {
                auto cursor = stmt.ExecuteDirect(sql);
                while (cursor.FetchRow())
                {
                    auto const columnName = Lightweight::detail::GetTextColumn(cursor, 1);
                    auto const dataType = Lightweight::detail::GetTextColumn(cursor, 2);
                    // CHARACTER_MAXIMUM_LENGTH is NULL for non-character columns —
                    // those rows are skipped silently.
                    auto const maxLengthOpt = cursor.GetNullableColumn<long long>(3);
                    if (!maxLengthOpt.has_value() || *maxLengthOpt <= 0)
                        continue;
                    auto const length = static_cast<std::size_t>(*maxLengthOpt);
                    auto const key = MigrationRenderContext::ColumnKey { .schema = std::string(schema),
                                                                         .table = std::string(table),
                                                                         .column = columnName };
                    // What this run declared is newer than the database, which a dry run does not change.
                    if (ctx.columnWidths.contains(key))
                        continue;
                    if (auto textType = TextTypeFromDataType(dataType, length))
                    {
                        ctx.textColumnTypes[key] = *textType;
                        ctx.columnNullability[key] =
                            Lightweight::detail::GetTextColumn(cursor, 4) == "NO" ? SqlNullable::NotNull : SqlNullable::Null;
                    }
                    if (auto const width = CharacterWidthFromDataType(dataType, length); width.value != 0)
                        ctx.columnWidths[key] = width;
                }
            }
            catch (SqlException const&) // NOLINT(bugprone-empty-catch) — see function comment
            {
                // Suppressed by design — see function-level comment.
            }
        };
    }
} // namespace

MigrationRenderContext MigrationManager::MakeRenderContext()
{
    return MigrationRenderContext {};
}

void MigrationManager::ApplySingleMigration(MigrationBase const& migration)
{
    auto ctx = MakeRenderContext();
    ctx.widthLookup = MakeWidthLookup(GetDataMapper().Connection());
    ApplySingleMigration(migration, ctx);
}

void MigrationManager::ApplySingleMigration(MigrationBase const& migration, MigrationRenderContext& context)
{
    // We are about to write a real `schema_migrations` row, so any overlay
    // entries contributed by plugin post-init hooks have to be materialised
    // first — both so dependency checks below see the full history and so the
    // table's row order matches the actual applied order. `PersistVirtualAppliedMigrations`
    // is a no-op when the overlay is empty.
    PersistVirtualAppliedMigrations();

    // Re-derive compat knobs for this specific migration. The column-width cache in
    // `context` persists across migrations (on purpose — CREATE TABLE in migration N
    // populates widths an INSERT in migration N+k consults); the per-migration knobs
    // do not.
    auto const flags = CompatFlagsFor(migration);
    context.lupTruncate = flags.contains(std::string(CompatFlagLupTruncateName));
    context.fkMatchReferencedText = flags.contains(std::string(CompatFlagFkMatchReferencedTextName));
    context.activeMigrationTimestamp = migration.GetTimestamp().value;
    context.activeMigrationTitle = std::string { migration.GetTitle() };
    // Check declared dependencies: every dependency must already be applied.
    if (auto const deps = migration.GetDependencies(); !deps.empty())
    {
        auto const applied = GetAppliedMigrationIds();
        for (auto const& dep: deps)
        {
            if (!std::ranges::contains(applied, dep))
            {
                throw std::runtime_error(
                    std::format("Migration '{}' (timestamp {}) cannot be applied: dependency {} is not applied.",
                                migration.GetTitle(),
                                migration.GetTimestamp().value,
                                dep.value));
            }
        }
    }

    auto& dm = GetDataMapper();
    SqlMigrationQueryBuilder migrationBuilder = dm.Connection().Migration();
    migration.Up(migrationBuilder);
    SqlMigrationPlan const plan = std::move(migrationBuilder).GetPlan();

    // Disable SQLite FK enforcement around the transaction so a table rebuild's DROP TABLE cannot
    // cascade or leave a referencing table's FK dangling (no-op off SQLite / when already disabled).
    auto const foreignKeysGuard = SqliteForeignKeysGuard { dm.Connection(), NeedsForeignKeysOff(plan) };
    auto transaction = SqlTransaction { dm.Connection(), SqlTransactionMode::ROLLBACK };

    auto const startTime = std::chrono::steady_clock::now();
    auto const skippedRows =
        ExecuteMigrationPlan(dm.Connection(), migration, plan, context, MigrationException::Operation::Apply);

    auto const elapsedMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime).count());

    auto const checksum = migration.ComputeChecksum();
    dm.CreateExplicit(SchemaMigration { .version = migration.GetTimestamp().value,
                                        .checksum = checksum,
                                        .applied_at = SqlDateTime::Now(),
                                        .author = MakeOptionalSqlString128(migration.GetAuthor()),
                                        .description = MakeOptionalSqlString1024(migration.GetDescription()),
                                        .execution_duration_ms = elapsedMs });
    foreignKeysGuard.CheckForeignKeys(CascadeDroppedTables(plan));
    transaction.Commit();
    // Reported only now: a migration that rolls back skipped nothing.
    ReportSkippedRows(skippedRows);
}

void MigrationManager::RevertSingleMigration(MigrationBase const& migration)
{
    // Revert deletes a `schema_migrations` row, so the overlay (if any) needs
    // to be drained first. A virtual-applied entry has no on-disk row to
    // remove; persisting it before the revert lets `DELETE FROM schema_migrations`
    // operate uniformly on the materialised history without a separate
    // overlay-aware code path.
    PersistVirtualAppliedMigrations();

    auto const applied = GetAppliedMigrationIds();
    if (!std::ranges::contains(applied, migration.GetTimestamp()))
    {
        throw std::runtime_error(std::format("Migration '{}' (timestamp {}) cannot be reverted: it is not applied.",
                                             migration.GetTitle(),
                                             migration.GetTimestamp().value));
    }
    if (auto const dependent =
            FindDependentLeftBehind(_migrations, ToTimestampSet(applied), { migration.GetTimestamp().value }))
        throw std::runtime_error(DependentLeftBehindMessage(*dependent->first, dependent->second));

    // Check if Down() is implemented before attempting revert
    if (!migration.HasDownImplementation())
    {
        throw std::runtime_error(std::format("Migration '{}' (timestamp {}) cannot be reverted: Down() is not implemented.",
                                             migration.GetTitle(),
                                             migration.GetTimestamp().value));
    }

    auto& dm = GetDataMapper();
    SqlMigrationQueryBuilder migrationBuilder = dm.Connection().Migration();
    migration.Down(migrationBuilder); // Use Down() to revert
    SqlMigrationPlan const plan = std::move(migrationBuilder).GetPlan();

    // See ApplySingleMigration.
    auto const foreignKeysGuard = SqliteForeignKeysGuard { dm.Connection(), NeedsForeignKeysOff(plan) };
    auto transaction = SqlTransaction { dm.Connection(), SqlTransactionMode::ROLLBACK };

    auto context = MigrationRenderContext {};
    auto const skippedRows =
        ExecuteMigrationPlan(dm.Connection(), migration, plan, context, MigrationException::Operation::Revert);

    foreignKeysGuard.CheckForeignKeys(CascadeDroppedTables(plan));
    dm.Query<SchemaMigration>().Where("version", "=", migration.GetTimestamp().value).Delete();
    transaction.Commit();
    ReportSkippedRows(skippedRows);
}

namespace
{
    /// Returns those of `pending` whose timestamp is `<= targetInclusive`, preserving the
    /// caller's order. If any kept migration depends on an excluded (`> targetInclusive`)
    /// pending migration that is also not in `applied`, throws — applying the kept set
    /// would violate the dependency contract, and `ValidateDependencies` already passed
    /// against the unfiltered set so we have to surface this here.
    std::list<MigrationBase const*> FilterPendingUpTo(std::list<MigrationBase const*> const& pending,
                                                      MigrationTimestamp targetInclusive,
                                                      std::vector<MigrationTimestamp> const& applied)
    {
        std::unordered_set<uint64_t> appliedSet;
        appliedSet.reserve(applied.size());
        for (auto const& a: applied)
            appliedSet.insert(a.value);

        std::unordered_set<uint64_t> includedSet;
        includedSet.reserve(pending.size());
        for (auto const* m: pending)
            if (m->GetTimestamp().value <= targetInclusive.value)
                includedSet.insert(m->GetTimestamp().value);

        for (auto const* m: pending)
        {
            if (m->GetTimestamp().value > targetInclusive.value)
                continue;
            for (auto const& dep: m->GetDependencies())
            {
                if (appliedSet.contains(dep.value) || includedSet.contains(dep.value))
                    continue;
                throw std::runtime_error(
                    std::format("Migration {} (\"{}\") depends on migration {}, which is past the requested "
                                "target {}. Migrating to this point would violate dependency ordering.",
                                m->GetTimestamp().value,
                                m->GetTitle(),
                                dep.value,
                                targetInclusive.value));
            }
        }

        std::list<MigrationBase const*> result;
        for (auto const* m: pending)
            if (m->GetTimestamp().value <= targetInclusive.value)
                result.push_back(m);
        return result;
    }
} // namespace

size_t MigrationManager::ApplyPendingMigrations(ExecuteCallback const& feedbackCallback)
{
    ValidateDependencies();
    auto const pendingMigrations = GetPending();

    // Shared render context so column-width state accumulates across the whole run —
    // a CREATE TABLE in migration N populates widths an INSERT in migration N+k will
    // consult when compat flags are active. The width-lookup fallback covers the case
    // where the destination table was already present from a previous run.
    auto context = MakeRenderContext();
    context.widthLookup = MakeWidthLookup(GetDataMapper().Connection());

#if !defined(__cpp_lib_ranges_enumerate)
    int index { -1 };
    for (auto const& migration: pendingMigrations)
    {
        ++index;
#else
    for (auto&& [index, migration]: pendingMigrations | std::views::enumerate)
    {
#endif
        if (feedbackCallback)
            feedbackCallback(*migration, static_cast<size_t>(index), pendingMigrations.size());
        ApplySingleMigration(*migration, context);
    }

    return pendingMigrations.size();
}

size_t MigrationManager::ApplyPendingMigrationsUpTo(MigrationTimestamp targetInclusive,
                                                    ExecuteCallback const& feedbackCallback)
{
    ValidateDependencies();
    auto const pendingMigrations = FilterPendingUpTo(GetPending(), targetInclusive, GetAppliedMigrationIds());

    auto context = MakeRenderContext();
    context.widthLookup = MakeWidthLookup(GetDataMapper().Connection());

#if !defined(__cpp_lib_ranges_enumerate)
    int index { -1 };
    for (auto const& migration: pendingMigrations)
    {
        ++index;
#else
    for (auto&& [index, migration]: pendingMigrations | std::views::enumerate)
    {
#endif
        if (feedbackCallback)
            feedbackCallback(*migration, static_cast<size_t>(index), pendingMigrations.size());
        ApplySingleMigration(*migration, context);
    }

    return pendingMigrations.size();
}

SqlTransaction MigrationManager::Transaction()
{
    return SqlTransaction { GetDataMapper().Connection() };
}

std::vector<std::string> MigrationManager::PreviewMigration(MigrationBase const& migration) const
{
    auto ctx = MakeRenderContext();
    ctx.widthLookup = MakeWidthLookup(GetDataMapper().Connection());
    return PreviewMigrationWithContext(migration, ctx);
}

std::vector<std::string> MigrationManager::PreviewMigrationWithContext(MigrationBase const& migration,
                                                                       MigrationRenderContext& context) const
{
    auto const flags = CompatFlagsFor(migration);
    context.lupTruncate = flags.contains(std::string(CompatFlagLupTruncateName));
    context.fkMatchReferencedText = flags.contains(std::string(CompatFlagFkMatchReferencedTextName));
    context.activeMigrationTimestamp = migration.GetTimestamp().value;
    context.activeMigrationTitle = std::string { migration.GetTitle() };

    auto& dm = GetDataMapper();
    SqlMigrationQueryBuilder migrationBuilder = dm.Connection().Migration();
    migration.Up(migrationBuilder);

    SqlMigrationPlan const plan = std::move(migrationBuilder).GetPlan();
    std::vector<std::string> out;
    for (auto const& step: plan.steps)
    {
        auto sql = RenderForMigration(migration, [&] { return ToSql(plan.formatter, step, context); });
        out.insert(out.end(), sql.begin(), sql.end());
    }
    return out;
}

std::vector<std::string> MigrationManager::PreviewPendingMigrations(ExecuteCallback const& feedbackCallback) const
{
    auto const pendingMigrations = GetPending();
    std::vector<std::string> allStatements;

    // See `ApplyPendingMigrations` — shared context so earlier CREATE TABLE widths are
    // visible to later INSERT/UPDATE preview rendering.
    auto context = MakeRenderContext();
    context.widthLookup = MakeWidthLookup(GetDataMapper().Connection());

#if !defined(__cpp_lib_ranges_enumerate)
    int index { -1 };
    for (auto const* migration: pendingMigrations)
    {
        ++index;
#else
    for (auto&& [index, migration]: pendingMigrations | std::views::enumerate)
    {
#endif
        if (feedbackCallback)
            feedbackCallback(*migration, static_cast<size_t>(index), pendingMigrations.size());

        auto statements = PreviewMigrationWithContext(*migration, context);
        allStatements.insert(allStatements.end(), statements.begin(), statements.end());
    }

    return allStatements;
}

std::vector<std::string> MigrationManager::PreviewPendingMigrationsUpTo(MigrationTimestamp targetInclusive,
                                                                        ExecuteCallback const& feedbackCallback) const
{
    auto const pendingMigrations = FilterPendingUpTo(GetPending(), targetInclusive, GetAppliedMigrationIds());
    std::vector<std::string> allStatements;

    auto context = MakeRenderContext();
    context.widthLookup = MakeWidthLookup(GetDataMapper().Connection());

#if !defined(__cpp_lib_ranges_enumerate)
    int index { -1 };
    for (auto const* migration: pendingMigrations)
    {
        ++index;
#else
    for (auto&& [index, migration]: pendingMigrations | std::views::enumerate)
    {
#endif
        if (feedbackCallback)
            feedbackCallback(*migration, static_cast<size_t>(index), pendingMigrations.size());

        auto statements = PreviewMigrationWithContext(*migration, context);
        allStatements.insert(allStatements.end(), statements.begin(), statements.end());
    }

    return allStatements;
}

std::string MigrationBase::ComputeChecksum() const
{
    // The builder needs a formatter, but only turning the steps into SQL uses it, so any one gives the same steps.
    auto builder = SqlMigrationQueryBuilder { SqlQueryFormatter::Sqlite() };
    Up(builder);
    auto const plan = std::move(builder).GetPlan();
    return SqlBackup::Sha256::Hash(Lightweight::detail::DescribeMigrationSteps(plan.steps));
}

std::string MigrationBase::ComputeChecksum(SqlQueryFormatter const& formatter) const
{
    SqlMigrationQueryBuilder builder(formatter);
    this->Up(builder);

    auto const plan = std::move(builder).GetPlan();
    auto const statements = RenderForMigration(*this, [&] { return plan.ToSql(); });

    std::string combined;
    for (auto const& sql: statements)
    {
        combined += sql;
        combined += '\n';
    }

    return SqlBackup::Sha256::Hash(combined);
}

namespace
{
    /// Whether an earlier release, which computed checksums from the generated SQL, stored @p checksum for this migration.
    /// @param migration The migration.
    /// @param checksum The stored checksum.
    /// @param formatter The formatter of the database that holds the checksum.
    /// @return True if @p checksum is the checksum of the SQL that @p migration generates now.
    bool IsSqlBasedChecksumOf(MigrationBase const& migration, std::string_view checksum, SqlQueryFormatter const& formatter)
    {
        return !checksum.empty() && checksum == migration.ComputeChecksum(formatter);
    }
} // namespace

MigrationManager::RewriteChecksumsResult MigrationManager::RewriteChecksums(bool dryRun)
{
    RewriteChecksumsResult result;
    result.wasDryRun = dryRun;

    auto& dm = GetDataMapper();
    auto const history = ReadMigrationHistory(dm.Connection(), ChosenSchema()).value_or(std::vector<HistoryEntry> {});

    auto transaction = SqlTransaction { dm.Connection(), SqlTransactionMode::ROLLBACK };

    for (auto const& [timestamp, stored]: history)
    {
        auto const* migration = GetMigration(timestamp);
        if (!migration)
        {
            result.unregisteredTimestamps.push_back(timestamp);
            continue;
        }

        auto const computed = migration->ComputeChecksum();
        if (stored == computed)
            continue;

        result.entries.push_back(ChecksumRewriteEntry {
            .timestamp = timestamp,
            .title = migration->GetTitle(),
            .oldChecksum = stored,
            .newChecksum = computed,
            .wasSqlBased = IsSqlBasedChecksumOf(*migration, stored, dm.Connection().QueryFormatter()),
        });

        if (!dryRun)
        {
            auto stmt = SqlStatement { dm.Connection() };
            stmt.Prepare(std::format(R"(UPDATE "{}" SET "checksum" = ? WHERE "version" = ?)", SchemaMigration::TableName));
            (void) stmt.Execute(computed, timestamp.value);
        }
    }

    if (!dryRun)
        transaction.Commit();

    return result;
}

std::vector<ChecksumVerificationResult> MigrationManager::VerifyChecksums() const
{
    std::vector<ChecksumVerificationResult> results;
    auto& dm = GetDataMapper();

    // Get all applied migrations with their checksums. The table may not yet
    // exist — that's the legitimate "fresh DB / overlay-only" state in the
    // post-overlay design, so the result is empty then. Virtual-applied overlay
    // entries are deliberately not checked here: they carry no stored checksum and
    // behave like the pre-checksum legacy rows (storedChecksum empty ⇒ treated as match).
    auto const history = ReadMigrationHistory(dm.Connection(), ChosenSchema()).value_or(std::vector<HistoryEntry> {});

    for (auto const& [timestamp, storedChecksum]: history)
    {
        auto const* migration = GetMigration(timestamp);

        if (!migration)
        {
            // Migration was applied but is no longer registered
            results.push_back(ChecksumVerificationResult { .timestamp = timestamp,
                                                           .title = "(Unknown Migration)",
                                                           .storedChecksum = storedChecksum,
                                                           .computedChecksum = "",
                                                           .matches = false });
            continue;
        }

        auto const computedChecksum = migration->ComputeChecksum();

        // Consider it a match if:
        // 1. Both checksums exist and are equal, OR
        // 2. Stored checksum is empty (migration was applied before checksums were implemented), OR
        // 3. An earlier release stored the checksum of the SQL, and the SQL is still the same.
        bool const matches = storedChecksum.empty() || storedChecksum == computedChecksum
                             || IsSqlBasedChecksumOf(*migration, storedChecksum, dm.Connection().QueryFormatter());

        // Only report actual mismatches (stored checksum exists but differs)
        if (!matches)
        {
            results.push_back(ChecksumVerificationResult { .timestamp = timestamp,
                                                           .title = migration->GetTitle(),
                                                           .storedChecksum = storedChecksum,
                                                           .computedChecksum = computedChecksum,
                                                           .matches = false });
        }
    }

    return results;
}

void MigrationManager::MarkMigrationAsApplied(MigrationBase const& migration)
{
    // Drain the overlay before writing this row. If the caller is bulk-marking
    // a sequence of migrations on top of a virtual-applied overlay, this is
    // also what guarantees the overlay timestamps land in the table ahead of
    // the new row — preserving the natural `version ASC` ordering on disk.
    PersistVirtualAppliedMigrations();

    auto& dm = GetDataMapper();

    // Check if already applied
    auto const appliedIds = GetAppliedMigrationIds();
    if (std::ranges::contains(appliedIds, migration.GetTimestamp()))
    {
        throw std::runtime_error(std::format("Migration '{}' (timestamp {}) is already marked as applied.",
                                             migration.GetTitle(),
                                             migration.GetTimestamp().value));
    }

    auto const checksum = migration.ComputeChecksum();

    // Insert into schema_migrations without executing Up(); duration stays null.
    dm.CreateExplicit(SchemaMigration {
        .version = migration.GetTimestamp().value,
        .checksum = checksum,
        .applied_at = SqlDateTime::Now(),
        .author = MakeOptionalSqlString128(migration.GetAuthor()),
        .description = MakeOptionalSqlString1024(migration.GetDescription()),
        .execution_duration_ms = std::nullopt,
    });
}

RevertResult MigrationManager::RevertToMigration(MigrationTimestamp target,
                                                 ExecuteCallback const& feedbackCallback,
                                                 std::function<bool()> const& stopRequested)
{
    RevertResult result;

    // Get all applied migrations
    auto appliedIds = GetAppliedMigrationIds();

    auto toRevert = std::vector<MigrationTimestamp> {};
    std::ranges::copy_if(appliedIds, std::back_inserter(toRevert), [&](MigrationTimestamp id) { return id > target; });
    if (toRevert.empty())
        return result; // Nothing to revert

    // A migration that stays must not lose one it depends on. Checked before anything is reverted.
    if (auto const dependent = FindDependentLeftBehind(_migrations, ToTimestampSet(appliedIds), ToTimestampSet(toRevert)))
    {
        result.failedAt = dependent->second;
        if (auto const* migration = GetMigration(dependent->second))
            result.failedTitle = std::string { migration->GetTitle() };
        result.errorMessage = DependentLeftBehindMessage(*dependent->first, dependent->second);
        return result;
    }
    toRevert = InRevertOrder(_migrations, std::move(toRevert));

    // Revert each migration
    size_t current = 0;
    for (auto const& timestamp: toRevert)
    {
        if (stopRequested && stopRequested())
        {
            result.stopped = true;
            return result;
        }

        auto const* migration = GetMigration(timestamp);

        if (!migration)
        {
            result.failedAt = timestamp;
            result.errorMessage = std::format(
                "Migration with timestamp {} is applied but not found in registered migrations.", timestamp.value);
            return result;
        }

        if (feedbackCallback)
        {
            feedbackCallback(*migration, current, toRevert.size());
        }

        try
        {
            RevertSingleMigration(*migration);
            result.revertedTimestamps.push_back(timestamp);
        }
        catch (MigrationException const& ex)
        {
            // Preserve the same timestamp mapping callers already rely on,
            // but pull the *structured* diagnostic fields out of the
            // exception — so the CLI and GUI can render a breakdown rather
            // than parsing a single formatted message.
            result.failedAt = timestamp;
            result.failedTitle = ex.GetMigrationTitle();
            result.failedStepIndex = ex.GetStepIndex();
            result.failedSql = ex.GetFailedSql();
            result.sqlState = ex.info().sqlState;
            result.nativeErrorCode = ex.info().nativeErrorCode;
            // errorMessage keeps the raw driver message (no migration prefix),
            // so CLI/GUI callers can build their own layout around it without
            // stripping the composed summary.
            result.errorMessage = ex.GetDriverMessage();
            return result;
        }
        catch (std::exception const& ex)
        {
            result.failedAt = timestamp;
            result.failedTitle = std::string { migration->GetTitle() };
            result.errorMessage = ex.what();
            return result;
        }

        ++current;
    }

    return result;
}

namespace
{
    /// @brief Builds the (catalog, schema, table) tuple used as a key in the fold result.
    SqlSchema::FullyQualifiedTableName MakeFqtn(std::string_view schema, std::string_view table)
    {
        return SqlSchema::FullyQualifiedTableName {
            .catalog = {},
            .schema = std::string(schema),
            .table = std::string(table),
        };
    }

    /// @brief Accumulates the steps of migrations into the schema they produce.
    ///
    /// Migrations may write the same name in several ways: in another case where the database takes no notice of it,
    /// and with or without the schema that unqualified names lead to. The name a table or column was created under is
    /// the one it keeps in the result.
    class PlanFolder
    {
      public:
        using Result = MigrationManager::PlanFoldingResult;
        using TableName = SqlSchema::FullyQualifiedTableName;

        /// @param formatter The formatter of the database.
        /// @param defaultSchema The schema unqualified names lead to; empty for the usual one of the database.
        /// @param result Receives the schema.
        PlanFolder(SqlQueryFormatter const& formatter, std::string_view defaultSchema, Result& result):
            _formatter { formatter },
            _defaultSchema { defaultSchema.empty() ? formatter.DefaultSchemaName() : defaultSchema },
            _result { result }
        {
        }

        /// @brief Adds the effect of one step.
        /// @param migration The migration the step is from.
        /// @param step The step.
        void Apply(MigrationBase const& migration, SqlMigrationPlanElement const& step)
        {
            std::visit(::Lightweight::detail::overloaded {
                           [&](SqlCreateTablePlan const& s) { CreateTable(s); },
                           [&](SqlAlterTablePlan const& s) { AlterTable(s); },
                           [&](SqlDropTablePlan const& s) { DropTable(NameInResult(s.schemaName, s.tableName)); },
                           [&](SqlCreateIndexPlan const& s) { AddIndex(s); },
                           [&](auto const& s) {
                               _result.dataSteps.push_back(Result::DataStep {
                                   .sourceTimestamp = migration.GetTimestamp(),
                                   .sourceTitle = std::string(migration.GetTitle()),
                                   .element = s,
                               });
                           },
                       },
                       step);
        }

      private:
        // {{{ names
        [[nodiscard]] bool Same(std::string_view a, std::string_view b) const
        {
            return _formatter.IdentifiersAreCaseInsensitive() ? IEqualsAscii(a, b) : a == b;
        }

        [[nodiscard]] bool SameSchema(std::string_view a, std::string_view b) const
        {
            return !_formatter.SupportsSchemas() || Same(a.empty() ? _defaultSchema : a, b.empty() ? _defaultSchema : b);
        }

        [[nodiscard]] auto Named(std::string_view name) const
        {
            return [this, name](auto const& other) {
                if constexpr (requires { other.name; })
                    return Same(other.name, name);
                else
                    return Same(other, name);
            };
        }

        /// The name under which the result has a table, or the given one when it has none.
        [[nodiscard]] TableName NameInResult(std::string_view schema, std::string_view table) const
        {
            auto name = MakeFqtn(schema, table);
            if (_result.tables.contains(name))
                return name;
            auto const it = std::ranges::find_if(_result.creationOrder, [&](TableName const& other) {
                return Same(other.table, table) && SameSchema(other.schema, schema);
            });
            return it == _result.creationOrder.end() ? name : *it;
        }

        /// Whether an index or a data step is about a table.
        [[nodiscard]] bool IsAbout(auto const& step, TableName const& table) const
        {
            return Same(step.tableName, table.table) && SameSchema(step.schemaName, table.schema);
        }

        /// Whether a foreign key of the table @p owner refers to another one. The schema the key names is empty for that
        /// of its owner.
        [[nodiscard]] bool RefersTo(std::string_view referencedSchema,
                                    std::string_view referencedTable,
                                    TableName const& owner,
                                    TableName const& table) const
        {
            return Same(referencedTable, table.table)
                   && SameSchema(referencedSchema.empty() ? owner.schema : referencedSchema, table.schema);
        }
        // }}}

        // {{{ columns in data steps and expressions
        /// Renames a column in the text of a condition or an expression, outside of string literals.
        ///
        /// The text of a sub-select names the columns of other tables too, so one that has any is left as it is.
        void RenameInExpression(std::string& expression, std::string_view oldName, std::string_view newName) const
        {
            if (ContainsKeyword(expression, "SELECT"))
                return;

            auto const oldQuoted = SqlQueryFormatter::QuoteIdentifier(oldName);
            auto const newQuoted = SqlQueryFormatter::QuoteIdentifier(newName);
            auto result = std::string {};
            auto position = std::size_t { 0 };
            while (position < expression.size())
            {
                auto const next = (std::max) (SkipOpaque(expression, position), position + 1);
                auto const part = std::string_view { expression }.substr(position, next - position);
                result += part.starts_with('"') && Same(part, oldQuoted) ? std::string_view { newQuoted } : part;
                position = next;
            }
            expression = std::move(result);
        }

        /// Renames a column where the recorded data steps of its table name it.
        void RenameColumnInDataSteps(TableName const& table, std::string_view oldName, std::string_view newName)
        {
            auto const rename = [&](std::string& name) {
                if (Same(name, oldName))
                    name = std::string { newName };
            };
            auto const renameCondition = [&](auto& step) {
                rename(step.whereColumn);
                for (auto& condition: step.furtherConditions)
                    rename(condition.column);
                RenameInExpression(step.whereExpression, oldName, newName);
            };
            for (auto& dataStep: _result.dataSteps)
                std::visit(::Lightweight::detail::overloaded {
                               [&](SqlInsertDataPlan& step) {
                                   if (!IsAbout(step, table))
                                       return;
                                   for (auto& [name, _]: step.columns)
                                       rename(name);
                                   std::ranges::for_each(step.keyColumns, rename);
                               },
                               [&](SqlUpdateDataPlan& step) {
                                   if (!IsAbout(step, table))
                                       return;
                                   for (auto& [name, _]: step.setColumns)
                                       rename(name);
                                   for (auto& [name, expression]: step.setExpressions)
                                   {
                                       rename(name);
                                       RenameInExpression(expression, oldName, newName);
                                   }
                                   renameCondition(step);
                               },
                               [&](SqlDeleteDataPlan& step) {
                                   if (IsAbout(step, table))
                                       renameCondition(step);
                               },
                               [](auto&) {},
                           },
                           dataStep.element);
        }

        /// Takes the values of a dropped column out of the recorded data steps of its table. A step that set nothing
        /// else goes. A condition on the column stays: which rows it chose can no longer be told.
        void RemoveColumnFromDataSteps(TableName const& table, std::string_view columnName)
        {
            auto const isColumn = [&](auto const& entry) {
                return Same(entry.first, columnName);
            };
            std::erase_if(_result.dataSteps, [&](Result::DataStep& dataStep) {
                return std::visit(::Lightweight::detail::overloaded {
                                      [&](SqlInsertDataPlan& step) {
                                          if (!IsAbout(step, table) || std::erase_if(step.columns, isColumn) == 0)
                                              return false;
                                          std::erase_if(step.keyColumns, Named(columnName));
                                          return step.columns.empty();
                                      },
                                      [&](SqlUpdateDataPlan& step) {
                                          if (!IsAbout(step, table)
                                              || std::erase_if(step.setColumns, isColumn)
                                                         + std::erase_if(step.setExpressions, isColumn)
                                                     == 0)
                                              return false;
                                          return step.setColumns.empty() && step.setExpressions.empty();
                                      },
                                      [](auto&) { return false; },
                                  },
                                  dataStep.element);
            });
        }
        // }}}

        // {{{ indexes
        void AddIndex(SqlCreateIndexPlan index)
        {
            auto name = NameInResult(index.schemaName, index.tableName);
            index.schemaName = std::move(name.schema);
            index.tableName = std::move(name.table);
            _result.indexes.push_back(std::move(index));
        }

        /// The name AddIndex gives the index of a column.
        [[nodiscard]] std::string GeneratedIndexName(SqlAlterTablePlan const& step, std::string_view columnName) const
        {
            return SqlQueryFormatter::IndexName(
                _formatter.SupportsSchemas() ? step.schemaName : std::string {}, step.tableName, columnName);
        }

        /// Drops an index as the migration runner does: the one of the given name; without one, that which has the
        /// generated name of the column, or else the one that got its generated name before a table or column was
        /// renamed. An index made under a name of its own is not found by its column.
        void DropIndex(Result::TableState& state,
                       TableName const& table,
                       SqlAlterTablePlan const& step,
                       std::string_view columnName,
                       std::string_view indexName)
        {
            auto const canonical = indexName.empty() ? GeneratedIndexName(step, columnName) : std::string { indexName };
            auto& indexes = _result.indexes;
            auto found = std::ranges::find_if(indexes, [&](SqlCreateIndexPlan const& index) {
                return IsAbout(index, table) && Same(index.indexName, canonical)
                       && (!indexName.empty() || std::ranges::any_of(index.columns, Named(columnName)));
            });
            if (found == indexes.end())
            {
                auto const declared = std::ranges::find_if(state.columns, [&](SqlColumnDeclaration const& column) {
                    return column.index && column.primaryKey == SqlPrimaryKeyType::NONE
                           && (indexName.empty() ? Same(column.name, columnName)
                                                 : Same(GeneratedIndexName(step, column.name), indexName));
                });
                if (declared != state.columns.end())
                {
                    declared->index = false;
                    declared->unique = false; // was the uniqueness of the index
                    return;
                }
                if (indexName.empty())
                    found = std::ranges::find_if(indexes, [&](SqlCreateIndexPlan const& index) {
                        return IsAbout(index, table) && index.columns.size() == 1 && Same(index.columns.front(), columnName)
                               && index.indexName.ends_with("_index");
                    });
            }
            if (found != indexes.end())
                indexes.erase(found);
        }
        // }}}

        // {{{ columns
        void AddColumn(Result::TableState& state, auto const& command)
        {
            state.columns.push_back(SqlColumnDeclaration {
                .name = command.columnName,
                .type = command.columnType,
                .required = command.nullable == SqlNullable::NotNull,
            });
        }

        /// Drops the key of a table whose database drops it with one of its columns. The others stay NOT NULL.
        void DropPrimaryKeyWith(Result::TableState& state, std::string_view columnName) const
        {
            auto const isKeyColumn = std::ranges::any_of(state.columns, [&](SqlColumnDeclaration const& column) {
                return column.primaryKey != SqlPrimaryKeyType::NONE && Same(column.name, columnName);
            });
            if (!isKeyColumn || !_formatter.DropColumnDropsPrimaryKey())
                return;
            for (auto& column: state.columns)
            {
                if (column.primaryKey == SqlPrimaryKeyType::NONE)
                    continue;
                if (column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT && !column.identity)
                    column.identity = SqlIdentityDefinition {};
                column.primaryKey = SqlPrimaryKeyType::NONE;
                column.primaryKeyIndex = 0;
                column.required = true;
                column.unique = false; // said of the key
                column.index = false;
            }
        }

        /// Removes a column with what depends on it: its foreign keys, its indexes and its values in data steps.
        void RemoveColumn(Result::TableState& state, TableName const& table, std::string_view columnName)
        {
            DropPrimaryKeyWith(state, columnName);
            std::erase_if(state.columns, Named(columnName));
            std::erase_if(state.compositeForeignKeys, [&](SqlCompositeForeignKeyConstraint const& fk) {
                return std::ranges::any_of(fk.columns, Named(columnName));
            });
            std::erase_if(_result.indexes, [&](SqlCreateIndexPlan const& index) {
                return IsAbout(index, table) && std::ranges::any_of(index.columns, Named(columnName));
            });
            RemoveColumnFromDataSteps(table, columnName);
        }

        /// Renames a column of a table, and where indexes, foreign keys and data steps name it.
        void RenameColumn(Result::TableState& state,
                          TableName const& table,
                          std::string_view oldName,
                          std::string const& newName)
        {
            auto const renameIn = [&](std::vector<std::string>& names) {
                std::ranges::replace_if(names, Named(oldName), newName);
            };
            for (auto& column: state.columns)
                if (Same(column.name, oldName))
                    column.name = newName;
            for (auto& fk: state.compositeForeignKeys)
                renameIn(fk.columns);
            for (auto& index: _result.indexes)
                if (IsAbout(index, table))
                {
                    renameIn(index.columns);
                    RenameInExpression(index.whereExpression, oldName, newName);
                }
            RenameColumnInDataSteps(table, oldName, newName);
            for (auto& [owner, other]: _result.tables)
            {
                for (auto& fk: other.compositeForeignKeys)
                    if (RefersTo(fk.referencedSchemaName, fk.referencedTableName, owner, table))
                        renameIn(fk.referencedColumns);
                for (auto& column: other.columns)
                    if (column.foreignKey && Same(column.foreignKey->columnName, oldName)
                        && RefersTo(column.foreignKey->schemaName, column.foreignKey->tableName, owner, table))
                        column.foreignKey->columnName = newName;
            }
        }
        // }}}

        // {{{ foreign keys
        /// Drops the foreign key of one column: a separate one, and the one its declaration carries.
        void DropForeignKey(Result::TableState& state, std::string_view columnName) const
        {
            std::erase_if(state.compositeForeignKeys, [&](SqlCompositeForeignKeyConstraint const& fk) {
                return fk.columns.size() == 1 && Same(fk.columns.front(), columnName);
            });
            for (auto& column: state.columns)
                if (Same(column.name, columnName))
                    column.foreignKey.reset();
        }
        // }}}

        // {{{ tables
        void CreateTable(SqlCreateTablePlan const& step)
        {
            auto const name = NameInResult(step.schemaName, step.tableName);
            auto [it, inserted] = _result.tables.try_emplace(name);
            if (inserted)
                _result.creationOrder.push_back(name);
            else if (step.ifNotExists)
                return; // The statement changes nothing.
            it->second.columns = step.columns;
            it->second.compositeForeignKeys = step.foreignKeys;
            it->second.ifNotExists = step.ifNotExists;
        }

        void AlterTable(SqlAlterTablePlan const& step)
        {
            auto const name = NameInResult(step.schemaName, step.tableName);
            for (auto const& command: step.commands)
            {
                // Looked up each time: a rename takes the table away from this name.
                auto const it = _result.tables.find(name);
                if (it == _result.tables.end())
                    return;
                Alter(it->second, name, step, command);
            }
        }

        /// Renames a table, and where indexes, foreign keys and data steps name it.
        void RenameTable(TableName const& oldName, std::string const& newTable)
        {
            auto const newName = MakeFqtn(oldName.schema, newTable);
            for (auto& [owner, state]: _result.tables)
            {
                for (auto& fk: state.compositeForeignKeys)
                    if (RefersTo(fk.referencedSchemaName, fk.referencedTableName, owner, oldName))
                        fk.referencedTableName = newTable;
                for (auto& column: state.columns)
                    if (column.foreignKey
                        && RefersTo(column.foreignKey->schemaName, column.foreignKey->tableName, owner, oldName))
                        column.foreignKey->tableName = newTable;
            }

            auto node = _result.tables.extract(oldName);
            node.key() = newName;
            _result.tables.insert(std::move(node));
            std::ranges::replace(_result.creationOrder, oldName, newName);

            // The recorded data steps run once the table has its last name.
            for (auto& dataStep: _result.dataSteps)
                std::visit(
                    [&](auto& step) {
                        if constexpr (requires { step.tableName; })
                            if (IsAbout(step, oldName))
                                step.tableName = newTable;
                    },
                    dataStep.element);
            for (auto& index: _result.indexes)
                if (IsAbout(index, oldName))
                    index.tableName = newTable;
        }

        /// Drops a table with its indexes and the data steps about it, and the foreign keys that refer to it unless the
        /// database keeps them.
        void DropTable(TableName const& name)
        {
            _result.tables.erase(name);
            std::erase(_result.creationOrder, name);
            std::erase_if(_result.indexes, [&](SqlCreateIndexPlan const& index) { return IsAbout(index, name); });
            std::erase_if(_result.dataSteps, [&](Result::DataStep const& dataStep) {
                return std::visit(
                    [&](auto const& step) {
                        if constexpr (requires { step.tableName; })
                            return IsAbout(step, name);
                        else
                            return false;
                    },
                    dataStep.element);
            });
            if (_formatter.DropTableKeepsReferences())
                return;
            for (auto& [owner, state]: _result.tables)
            {
                std::erase_if(state.compositeForeignKeys, [&](SqlCompositeForeignKeyConstraint const& fk) {
                    return RefersTo(fk.referencedSchemaName, fk.referencedTableName, owner, name);
                });
                for (auto& column: state.columns)
                    if (column.foreignKey
                        && RefersTo(column.foreignKey->schemaName, column.foreignKey->tableName, owner, name))
                        column.foreignKey.reset();
            }
        }

        /// Applies one ALTER TABLE command to a table.
        void Alter(Result::TableState& state,
                   TableName const& table,
                   SqlAlterTablePlan const& step,
                   SqlAlterTableCommand const& command)
        {
            namespace Commands = SqlAlterTableCommands;
            std::visit(
                ::Lightweight::detail::overloaded {
                    [&](Commands::RenameTable const& c) { RenameTable(table, c.newTableName); },
                    [&](Commands::AddColumn const& c) { AddColumn(state, c); },
                    [&](Commands::AddColumnIfNotExists const& c) {
                        if (std::ranges::none_of(state.columns, Named(c.columnName)))
                            AddColumn(state, c);
                    },
                    [&](Commands::AlterColumn const& c) {
                        for (auto& column: state.columns)
                            if (Same(column.name, c.columnName))
                            {
                                column.type = c.columnType;
                                column.required = c.nullable == SqlNullable::NotNull;
                            }
                    },
                    [&](Commands::RenameColumn const& c) { RenameColumn(state, table, c.oldColumnName, c.newColumnName); },
                    [&](Commands::DropColumn const& c) { RemoveColumn(state, table, c.columnName); },
                    [&](Commands::DropColumnIfExists const& c) { RemoveColumn(state, table, c.columnName); },
                    [&](Commands::AddIndex const& c) {
                        AddIndex({
                            .schemaName = table.schema,
                            .indexName = GeneratedIndexName(step, c.columnName),
                            .tableName = table.table,
                            .columns = { c.columnName },
                            .unique = c.unique,
                        });
                    },
                    [&](Commands::DropIndex const& c) { DropIndex(state, table, step, c.columnName, c.indexName); },
                    [&](Commands::DropIndexIfExists const& c) { DropIndex(state, table, step, c.columnName, c.indexName); },
                    [&](Commands::AddForeignKey const& c) {
                        // A key of one column goes to the same list as the others, which is simpler to follow across
                        // renames and drops.
                        state.compositeForeignKeys.push_back(SqlCompositeForeignKeyConstraint {
                            .columns = { c.columnName },
                            .referencedTableName = c.referencedColumn.tableName,
                            .referencedColumns = { c.referencedColumn.columnName },
                            .onDelete = c.referencedColumn.onDelete,
                            .onUpdate = c.referencedColumn.onUpdate,
                            .constraintName = c.constraintName,
                            .referencedSchemaName = c.referencedColumn.schemaName,
                        });
                    },
                    [&](Commands::AddCompositeForeignKey const& c) {
                        state.compositeForeignKeys.push_back(SqlCompositeForeignKeyConstraint {
                            .columns = c.columns,
                            .referencedTableName = c.referencedTableName,
                            .referencedColumns = c.referencedColumns,
                            .onDelete = c.onDelete,
                            .onUpdate = c.onUpdate,
                            .constraintName = c.constraintName,
                            .referencedSchemaName = c.referencedSchemaName,
                        });
                    },
                    [&](Commands::DropForeignKey const& c) { DropForeignKey(state, c.columnName); },
                },
                command);
        }
        // }}}

        SqlQueryFormatter const& _formatter;
        std::string_view _defaultSchema;
        Result& _result;
    };
} // namespace

MigrationManager::PlanFoldingResult MigrationManager::FoldRegisteredMigrations(
    SqlQueryFormatter const& formatter, std::optional<MigrationTimestamp> upToInclusive) const
{
    auto migrations = MigrationList {};
    std::ranges::copy_if(_migrations, std::back_inserter(migrations), [&](MigrationBase const* migration) {
        return !upToInclusive.has_value() || migration->GetTimestamp() <= *upToInclusive;
    });

    auto result = FoldMigrations(formatter, migrations, ChosenSchema());

    // Releases that fall within the fold range.
    auto const cutoff = upToInclusive.value_or(MigrationTimestamp { std::numeric_limits<uint64_t>::max() });
    for (auto const& release: _releases)
        if (release.highestTimestamp <= cutoff)
            result.releases.push_back(release);

    return result;
}

MigrationManager::PlanFoldingResult MigrationManager::FoldMigrations(SqlQueryFormatter const& formatter,
                                                                     MigrationList const& migrations,
                                                                     std::string_view defaultSchema)
{
    auto result = PlanFoldingResult {};
    auto folder = PlanFolder { formatter, defaultSchema, result };

    // Walk migrations in the order they are applied in.
    for (auto const* migration: InDependencyOrder(migrations))
    {
        result.foldedMigrations.emplace_back(migration->GetTimestamp(), std::string(migration->GetTitle()));

        SqlMigrationQueryBuilder builder { formatter };
        migration->Up(builder);
        for (auto const& step: std::move(builder).GetPlan().steps)
            folder.Apply(*migration, step);
    }

    return result;
}

namespace
{
    /// @brief Returns true when `liveType` and `intendedType` form a valid Unicode-upgrade
    /// pair: live is byte-counted (`Char` / `Varchar`), intended is char-counted (`NChar`
    /// / `NVarchar`), and the declared `size` matches. Same-size matching is the
    /// conservative rule — it avoids accidentally widening a column whose declared size
    /// the migrations changed in tandem with the type.
    bool IsUnicodeUpgradeCandidate(SqlColumnTypeDefinition const& liveType, SqlColumnTypeDefinition const& intendedType)
    {
        if (auto const* lc = std::get_if<SqlColumnTypeDefinitions::Char>(&liveType))
            if (auto const* ic = std::get_if<SqlColumnTypeDefinitions::NChar>(&intendedType))
                return lc->size == ic->size;
        if (auto const* lv = std::get_if<SqlColumnTypeDefinitions::Varchar>(&liveType))
            if (auto const* iv = std::get_if<SqlColumnTypeDefinitions::NVarchar>(&intendedType))
                return lv->size == iv->size;
        return false;
    }
} // namespace

namespace
{
    /// The applied ones of @p migrations: those a hard reset undoes.
    /// @param migrations The registered migrations.
    /// @param appliedIds The migrations that are applied.
    /// @param history The migrations the database records, or nothing without a history.
    /// @return The applied migrations.
    /// @throws std::runtime_error when the database records migrations and none of them is registered.
    template <typename History>
    [[nodiscard]] MigrationManager::MigrationList MigrationsToReset(MigrationManager::MigrationList const& migrations,
                                                                    std::vector<MigrationTimestamp> const& appliedIds,
                                                                    History const& history)
    {
        auto applied = MigrationManager::MigrationList {};
        std::ranges::copy_if(migrations, std::back_inserter(applied), [&](MigrationBase const* migration) {
            return std::ranges::contains(appliedIds, migration->GetTimestamp());
        });
        if (applied.empty() && history && !history->empty())
            throw std::runtime_error("Refusing the hard reset: none of the applied migrations is registered, so the tables "
                                     "to drop are not known. Check the plugins directory.");
        return applied;
    }

    /// @brief The schemas the server resolves an unqualified table name through, in order: on SQL
    /// Server the user's default schema, then `dbo`; on PostgreSQL every existing schema of the
    /// search path. Empty for a dialect without schemas.
    [[nodiscard]] std::vector<std::string> NameResolutionSchemas(SqlStatement& stmt)
    {
        switch (stmt.Connection().ServerType())
        {
            case SqlServerType::MICROSOFT_SQL:
                return { stmt.ExecuteDirectScalar<std::string>("SELECT SCHEMA_NAME()").value_or(std::string {}), "dbo" };
            case SqlServerType::POSTGRESQL: {
                auto schemas = std::vector<std::string> {};
                auto cursor = stmt.ExecuteDirect("SELECT CAST(path.name AS TEXT) FROM "
                                                 "unnest(current_schemas(false)) WITH ORDINALITY AS path (name, position) "
                                                 "ORDER BY path.position");
                while (cursor.FetchRow())
                    schemas.push_back(Lightweight::detail::GetTextColumn(cursor, 1));
                return schemas;
            }
            default:
                return {};
        }
    }

    /// Lists what goes with the dropped tables although no migration made it: views on them, and foreign keys that
    /// preserved tables have to them.
    /// @param stmt The statement to read the catalog with.
    /// @param liveTables The tables of the database.
    /// @param[in,out] result Names the tables, and receives the rest.
    void NoteDroppedDependents(SqlStatement& stmt,
                               SqlSchema::TableList const& liveTables,
                               MigrationManager::HardResetResult& result)
    {
        auto const& formatter = stmt.Connection().QueryFormatter();
        auto views = std::set<std::string> {};
        for (auto const& table: result.droppedTables)
        {
            auto const query = formatter.DependentViewsQuery(table.schema, table.table);
            if (query.empty())
                break;
            auto cursor = stmt.ExecuteDirect(query);
            while (cursor.FetchRow())
                views.insert(::Lightweight::detail::GetTextColumn(cursor, 1));
        }
        result.droppedViews.assign(views.begin(), views.end());

        if (formatter.DropTableKeepsReferences())
            return;
        auto const dropped = std::set(result.droppedTables.begin(), result.droppedTables.end());
        auto const preserved = std::set(result.preservedTables.begin(), result.preservedTables.end());
        for (auto const& table: liveTables)
            if (preserved.contains(MakeFqtn(table.schema, table.name)))
                std::ranges::copy_if(
                    table.foreignKeys, std::back_inserter(result.droppedForeignKeys), [&](auto const& foreignKey) {
                        auto const& referenced = foreignKey.primaryKey.table;
                        return dropped.contains(
                            MakeFqtn(referenced.schema.empty() ? table.schema : referenced.schema, referenced.table));
                    });
    }
} // namespace

MigrationManager::HardResetResult MigrationManager::HardReset(ExecutionMode mode)
{
    auto const dryRun = mode == ExecutionMode::DryRun;
    HardResetResult result;
    result.wasDryRun = dryRun;

    auto& dm = GetDataMapper();
    auto const& formatter = dm.Connection().QueryFormatter();

    // Only what is applied made tables: a pending migration may create one of the name of a user's table.
    auto const applied =
        MigrationsToReset(_migrations, GetAppliedMigrationIds(), ReadMigrationHistory(dm.Connection(), ChosenSchema()));
    auto const fold = FoldMigrations(formatter, applied, ChosenSchema());

    // Discover live tables. SchemaMigration handling is separate.
    auto stmt = SqlStatement { dm.Connection() };
    auto const liveTables = SqlSchema::ReadAllTables(stmt, std::string {}, std::string {});

    // Bookkeeping tables owned by the active advisory-lock handler
    // (`_lightweight_locks` on SQLite; empty on SQL Server / PostgreSQL
    // since they use server-native advisory locks). These belong to
    // Lightweight infrastructure, not user data, so they're dropped
    // alongside `schema_migrations` and never reported as preserved.
    auto const bookkeepingTableNames = formatter.AdvisoryLockOps().BookkeepingTableNames();
    std::set<std::string_view> const bookkeepingNamesSet { bookkeepingTableNames.begin(), bookkeepingTableNames.end() };

    // A name without a schema leads to the schemas in this order. The tables of any other are somebody else's.
    auto const live = Lightweight::detail::LiveSchemaIndex {
        liveTables,
        fold,
        formatter.IdentifiersAreCaseInsensitive(),
        ChosenSchema().empty() ? NameResolutionSchemas(stmt) : std::vector { std::string { ChosenSchema() } },
    };
    auto const findLive = [&](std::string const& schema, std::string const& table) {
        return formatter.SupportsSchemas() ? live.OwnLiveTable(schema, table) : live.LiveTable({}, table);
    };

    // Walk in reverse creation order so dependent tables get dropped first.
    auto dropped = std::set<SqlSchema::Table const*> {};
    for (auto const& key: std::ranges::reverse_view(fold.creationOrder))
    {
        auto const* const table = findLive(key.schema, key.table);
        if (!table)
            result.absentTables.push_back(key);
        else if (dropped.insert(table).second)
            result.droppedTables.push_back(MakeFqtn(table->schema, table->name));
    }

    // Live tables not declared by any migration → preserved (user-owned).
    auto const* const history = findLive({}, std::string { SchemaMigration::TableName });
    auto const* const backupRecords = findLive({}, std::string { BackupRecordTableName });
    for (auto const& t: liveTables)
        if (&t != history && &t != backupRecords && !bookkeepingNamesSet.contains(t.name) && !dropped.contains(&t))
            result.preservedTables.push_back(MakeFqtn(t.schema, t.name));

    result.schemaBackupsDropped = backupRecords != nullptr;
    NoteDroppedDependents(stmt, liveTables, result);

    if (dryRun)
        return result;

    // Drop in batches and commit each one. A single transaction over hundreds of tables
    // exhausts Postgres's per-transaction lock pool (each `DROP TABLE ... CASCADE` takes
    // an AccessExclusiveLock and any locks from CASCADE-triggered drops, capped by
    // `max_locks_per_transaction * (max_connections + max_prepared_transactions)`).
    // 32 keeps us well under the default 64 per-transaction limit even when CASCADE
    // pulls in dependent objects.
    constexpr std::size_t dropBatchSize = 32;

    auto dropOne = [&](SqlSchema::FullyQualifiedTableName const& key) {
        auto const sqls = formatter.DropTable(key.schema, key.table, /*ifExists=*/true, /*cascade=*/true);
        for (auto const& sql: sqls)
            stmt.ExecuteDirect(sql).ConsumePendingResults();
    };

    // SQLite: dropping a table with enforcement on deletes the rows of tables that refer to it, the user's included.
    auto const foreignKeysGuard = SqliteForeignKeysGuard { dm.Connection(), /*rebuildsTables=*/true, /*isChecked=*/false };

    auto runBatch = [&](auto&& batch) {
        auto transaction = SqlTransaction { dm.Connection(), SqlTransactionMode::ROLLBACK };
        std::ranges::for_each(batch, dropOne);
        transaction.Commit();
    };

#if defined(__cpp_lib_ranges_chunk) && __cpp_lib_ranges_chunk >= 202202L
    for (auto&& batch: result.droppedTables | std::views::chunk(dropBatchSize))
        runBatch(batch);
#else
    // Fallback for stdlibs that do not yet ship `std::views::chunk` (C++23).
    auto const tables = std::span { result.droppedTables };
    for (std::size_t offset = 0; offset < tables.size(); offset += dropBatchSize)
    {
        auto const count = std::min(dropBatchSize, tables.size() - offset);
        runBatch(tables.subspan(offset, count));
    }
#endif

    auto const dropInOwnTransaction = [&](SqlSchema::Table const& table) {
        auto transaction = SqlTransaction { dm.Connection(), SqlTransactionMode::ROLLBACK };
        auto const sqls = formatter.DropTable(table.schema, table.name, /*ifExists=*/true, /*cascade=*/true);
        for (auto const& sql: sqls)
            stmt.ExecuteDirect(sql).ConsumePendingResults();
        transaction.Commit();
    };

    if (history)
    {
        dropInOwnTransaction(*history);
        result.schemaMigrationsDropped = true;
    }

    if (backupRecords)
        dropInOwnTransaction(*backupRecords);

    // Drop any advisory-lock bookkeeping tables (`_lightweight_locks` on
    // SQLite). On engines with server-native advisory locks the list is
    // empty and this loop is a no-op. We drop these *after*
    // `schema_migrations` so a partial failure during the migration drop
    // pass doesn't strand the lock table; the same `IF EXISTS` semantics
    // make the operation idempotent when tooling reruns hard-reset.
    for (auto const& tableName: bookkeepingTableNames)
        if (auto const* const table = findLive({}, std::string { tableName }))
            dropInOwnTransaction(*table);

    return result;
}

namespace
{
    using ::Lightweight::detail::LiveSchemaIndex;

    /// @brief One affected table's worth of upgrade context — gathered offline before
    /// any DDL runs so the executor below can iterate without touching the live DB.
    struct UnicodeUpgradePending
    {
        SqlSchema::FullyQualifiedTableName key;
        std::vector<MigrationManager::ColumnUpgradeEntry> columns;
        std::vector<SqlSchema::ForeignKeyConstraint> affectedFks;
    };

    /// @brief Whether a list has a foreign key already: that of a table to itself is among its own keys and among those
    /// of others. Not every driver tells the schema or the name of a key in both directions.
    bool IsListed(std::vector<SqlSchema::ForeignKeyConstraint> const& keys, SqlSchema::ForeignKeyConstraint const& key)
    {
        return std::ranges::any_of(keys, [&](SqlSchema::ForeignKeyConstraint const& other) {
            return IEqualsAscii(other.foreignKey.table.table, key.foreignKey.table.table)
                   && IEqualsAscii(other.primaryKey.table.table, key.primaryKey.table.table)
                   && other.foreignKey.columns == key.foreignKey.columns
                   && other.primaryKey.columns == key.primaryKey.columns
                   && (other.foreignKey.table.schema == key.foreignKey.table.schema || other.foreignKey.table.schema.empty()
                       || key.foreignKey.table.schema.empty());
        });
    }

    /// @brief Walks one folded table's columns against the live schema and returns
    /// a `UnicodeUpgradePending` if any column qualifies. Returns `nullopt` when no
    /// columns drift. The entries carry the live table and column names.
    std::optional<UnicodeUpgradePending> ComputeUpgradeForTable(
        SqlSchema::FullyQualifiedTableName const& folded,
        MigrationManager::PlanFoldingResult::TableState const& foldedState,
        SqlSchema::Table const& live,
        LiveSchemaIndex const& schema,
        SqlQueryFormatter const& formatter)
    {
        UnicodeUpgradePending p;
        p.key = SqlSchema::FullyQualifiedTableName { .catalog = folded.catalog,
                                                     .schema = live.schema.empty() ? folded.schema : live.schema,
                                                     .table = live.name };

        std::set<std::string> upgradeColumnNames;
        for (auto const& intendedCol: foldedState.columns)
        {
            auto const* liveColumn = schema.LiveColumn(live, intendedCol.name);
            if (!liveColumn)
                continue;
            // The driver may report another type than the one the column was declared with.
            auto const liveType =
                formatter.ExistingColumnDefinition(liveColumn->type, liveColumn->dialectDependantTypeString);
            if (!IsUnicodeUpgradeCandidate(liveType, intendedCol.type))
                continue;
            p.columns.push_back(MigrationManager::ColumnUpgradeEntry {
                .table = p.key,
                .column = liveColumn->name,
                .liveType = liveType,
                .intendedType = intendedCol.type,
                .nullable = liveColumn->isNullable,
                .joinedByForeignKeyTo = {},
            });
            upgradeColumnNames.insert(liveColumn->name);
        }

        if (p.columns.empty())
            return std::nullopt;

        auto const fkTouchesUpgradeCol = [&](std::vector<std::string> const& cols) {
            return std::ranges::any_of(cols, [&](std::string const& c) { return upgradeColumnNames.contains(c); });
        };
        for (auto const& fk: live.foreignKeys)
            if (fkTouchesUpgradeCol(fk.foreignKey.columns))
                p.affectedFks.push_back(fk);
        for (auto const& fk: live.externalForeignKeys)
            if (fkTouchesUpgradeCol(fk.primaryKey.columns) && !IsListed(p.affectedFks, fk))
                p.affectedFks.push_back(fk);

        return p;
    }

    /// @brief One column being upgraded, as `ForeignKeyJoinWalker` sees it, under its live names.
    struct UpgradedColumn
    {
        std::string schema;
        std::string table;
        std::string column;
        SqlColumnTypeDefinition liveType;
        SqlColumnTypeDefinition intendedType;
    };

    /// @brief Follows the foreign keys of every column being upgraded, on either side of the key
    /// and transitively, and adds each joined column to the pending upgrades, declared or not —
    /// for dialects whose foreign keys need both sides to share one text type. A joined column
    /// qualifies when it has the upgraded column's narrow type and size and no migration declares
    /// it with another type; the others are collected as refusals. Foreign-key endpoints are
    /// catalog names and carry their schema, so each resolves to its own live table.
    class ForeignKeyJoinWalker
    {
      public:
        ForeignKeyJoinWalker(std::vector<UnicodeUpgradePending>& pending,
                             LiveSchemaIndex const& schema,
                             SqlQueryFormatter const& formatter):
            _pending { pending },
            _schema { schema },
            _formatter { formatter }
        {
            for (auto const index: std::views::iota(std::size_t { 0 }, pending.size()))
            {
                auto const& p = pending[index];
                auto const* live = schema.LiveTable(p.key.schema, p.key.table);
                if (!live)
                    continue;
                _pendingByTable.emplace(std::pair { live->schema, live->name }, index);
                _followedFks.insert(p.affectedFks.begin(), p.affectedFks.end());
                for (auto const& c: p.columns)
                {
                    _visited.emplace(live->schema, live->name, c.column);
                    _worklist.push_back(UpgradedColumn { .schema = live->schema,
                                                         .table = live->name,
                                                         .column = c.column,
                                                         .liveType = c.liveType,
                                                         .intendedType = c.intendedType });
                }
            }
        }

        /// @brief Walks until every joined column has been seen.
        /// @throws std::runtime_error naming every joined column that does not qualify.
        void Run()
        {
            while (!_worklist.empty())
            {
                auto const from = std::move(_worklist.back());
                _worklist.pop_back();
                if (auto const* live = _schema.LiveTable(from.schema, from.table))
                {
                    Walk(from, live->externalForeignKeys, /*fromIsReferenced=*/true);
                    Walk(from, live->foreignKeys, /*fromIsReferenced=*/false);
                }
            }
            NameJoinedColumns();
        }

      private:
        /// Follows each of @p keys from the side being upgraded to the other side, column by column.
        void Walk(UpgradedColumn const& from,
                  std::vector<SqlSchema::ForeignKeyConstraint> const& keys,
                  bool fromIsReferenced)
        {
            for (auto const& fk: keys)
            {
                auto const& fromSide = fromIsReferenced ? fk.primaryKey : fk.foreignKey;
                auto const& otherSide = fromIsReferenced ? fk.foreignKey : fk.primaryKey;
                for (auto const index:
                     std::views::iota(std::size_t { 0 }, std::min(fromSide.columns.size(), otherSide.columns.size())))
                    if (fromSide.columns[index] == from.column)
                        Join(from, fk, otherSide.table, otherSide.columns[index]);
            }
        }

        /// Upgrades @p tableName.@p columnName along with @p from, or records why it cannot be.
        void Join(UpgradedColumn const& from,
                  SqlSchema::ForeignKeyConstraint const& fk,
                  SqlSchema::FullyQualifiedTableName const& tableName,
                  std::string const& columnName)
        {
            auto const* table = _schema.LiveTable(tableName.schema, tableName.table);
            auto const* column = table ? _schema.LiveColumn(*table, columnName) : nullptr;
            if (!column || !_visited.emplace(table->schema, table->name, column->name).second)
                return;
            auto const declaredType = _schema.DeclaredType(*table, column->name);
            if (column->type != from.liveType || (declaredType && *declaredType != from.intendedType))
            {
                _refusals.push_back(Refusal {
                    .column = { .schema = table->schema, .table = table->name, .column = column->name },
                    .types = std::format("{}{}",
                                         _formatter.ColumnType(column->type),
                                         declaredType ? std::format(", declared {}", _formatter.ColumnType(*declaredType))
                                                      : std::string {}),
                    .from = { .schema = from.schema, .table = from.table, .column = from.column },
                    .fromTypes = std::format(
                        "{} to {}", _formatter.ColumnType(from.liveType), _formatter.ColumnType(from.intendedType)),
                });
                return;
            }
            auto& target = PendingFor(*table);
            _joins.push_back(Joined {
                .pendingIndex = _pendingByTable.at(std::pair { table->schema, table->name }),
                .columnIndex = target.columns.size(),
                .from = { .schema = from.schema, .table = from.table, .column = from.column },
            });
            target.columns.push_back(MigrationManager::ColumnUpgradeEntry {
                .table = target.key,
                .column = column->name,
                .liveType = column->type,
                .intendedType = from.intendedType,
                .nullable = column->isNullable,
                .joinedByForeignKeyTo = {},
            });
            if (_followedFks.insert(fk).second)
                target.affectedFks.push_back(fk);
            _worklist.push_back(UpgradedColumn { .schema = table->schema,
                                                 .table = table->name,
                                                 .column = column->name,
                                                 .liveType = column->type,
                                                 .intendedType = from.intendedType });
        }

        /// A column by its live names.
        struct ColumnName
        {
            std::string schema;
            std::string table;
            std::string column;
        };

        /// A joined column that cannot be upgraded, and the upgraded column it is joined to.
        struct Refusal
        {
            ColumnName column;
            std::string types;
            ColumnName from;
            std::string fromTypes;
        };

        /// A joined column added to `_pending`, and the upgraded column it is joined to.
        struct Joined
        {
            std::size_t pendingIndex;
            std::size_t columnIndex;
            ColumnName from;
        };

        /// Names the joined and refused columns, `schema.table.column` when the plan spans
        /// several schemas, and throws if any joined column was refused.
        void NameJoinedColumns()
        {
            auto schemas = std::set<std::string> {};
            for (auto const& p: _pending)
                schemas.insert(p.key.schema);
            for (auto const& refusal: _refusals)
            {
                schemas.insert(refusal.column.schema);
                schemas.insert(refusal.from.schema);
            }
            auto const spansSchemas = schemas.size() > 1;
            auto const name = [spansSchemas](ColumnName const& column) {
                return spansSchemas && !column.schema.empty()
                           ? std::format("{}.{}.{}", column.schema, column.table, column.column)
                           : std::format("{}.{}", column.table, column.column);
            };

            for (auto const& joined: _joins)
                _pending[joined.pendingIndex].columns[joined.columnIndex].joinedByForeignKeyTo = name(joined.from);

            if (_refusals.empty())
                return;
            auto refused = std::string {};
            for (auto const& refusal: _refusals)
                refused += std::format("{}{} ({}) joined to {} ({})",
                                       refused.empty() ? "" : ", ",
                                       name(refusal.column),
                                       refusal.types,
                                       name(refusal.from),
                                       refusal.fromTypes);
            throw std::runtime_error(
                std::format("cannot change the column types: these columns are joined by a foreign key to a column being "
                            "upgraded but differ from it in type or declaration, so they cannot be upgraded with it; "
                            "align them first: {}",
                            refused));
        }

        /// The pending upgrade of the live @p table, added when the table has none yet.
        UnicodeUpgradePending& PendingFor(SqlSchema::Table const& table)
        {
            auto const [entry, added] = _pendingByTable.try_emplace(std::pair { table.schema, table.name }, _pending.size());
            if (added)
                _pending.push_back(UnicodeUpgradePending {
                    .key = { .catalog = {}, .schema = table.schema, .table = table.name },
                    .columns = {},
                    .affectedFks = {},
                });
            return _pending[entry->second];
        }

        std::vector<UnicodeUpgradePending>& _pending;
        LiveSchemaIndex const& _schema;
        SqlQueryFormatter const& _formatter;
        std::map<std::pair<std::string, std::string>, std::size_t> _pendingByTable;
        std::set<std::tuple<std::string, std::string, std::string>> _visited;
        std::set<SqlSchema::ForeignKeyConstraint> _followedFks;
        std::vector<UpgradedColumn> _worklist;
        std::vector<Refusal> _refusals;
        std::vector<Joined> _joins;
    };

    /// @brief Rewrites every flagged column's type inside one SQLite-stored `CREATE TABLE` body. Columns we
    /// cannot locate are left at their old declaration — the next migration touching that column will
    /// surface the drift.
    std::string RewriteSqliteCreateTableTypes(std::string createSql,
                                              std::map<std::string, std::string> const& newTypeByColumn)
    {
        for (auto const& [column, newType]: newTypeByColumn)
            if (auto const definition = LocateColumnDefinition(createSql, column))
                createSql.replace(definition->afterName, definition->typeEnd - definition->afterName, " " + newType);
        return createSql;
    }

    /// @brief Apply the SQLite-specific upgrade path. Each affected table gets a
    /// `RebuildSqliteTable` round-trip with a transformer that rewrites the stored
    /// `CREATE TABLE` body in-place. SQLite's lack of column-type ALTER means a full
    /// rebuild is the canonical recipe — see `RebuildSqliteTable` for the rationale.
    void ExecuteSqliteUpgrade(SqlConnection& connection,
                              SqlQueryFormatter const& formatter,
                              std::vector<UnicodeUpgradePending> const& pending,
                              ::Lightweight::detail::UnicodeUpgradeProgress& progress)
    {
        for (auto const index: std::views::iota(std::size_t { 0 }, pending.size()))
        {
            auto const& p = pending[index];
            progress.TableAltering(index);
            std::map<std::string, std::string> newTypeByColumn;
            for (auto const& c: p.columns)
                newTypeByColumn.emplace(c.column, formatter.ColumnType(c.intendedType));

            RebuildSqliteTable(connection, p.key.table, [&](std::string createSql) {
                return RewriteSqliteCreateTableTypes(std::move(createSql), newTypeByColumn);
            });
            progress.TableAltered(index);
        }
    }

    /// @brief The single-column foreign keys of @p unit that touch an upgraded column, each once
    /// (both of its tables may record it).
    [[nodiscard]] std::set<SqlSchema::ForeignKeyConstraint> UnitForeignKeys(std::vector<UnicodeUpgradePending> const& unit)
    {
        auto foreignKeys = std::set<SqlSchema::ForeignKeyConstraint> {};
        for (auto const& p: unit)
            for (auto const& fk: p.affectedFks)
                if (fk.foreignKey.columns.size() == 1)
                    foreignKeys.insert(fk);
        return foreignKeys;
    }

    /// @brief Build the ALTER-column commands for one affected table.
    [[nodiscard]] std::vector<SqlAlterTableCommand> BuildAlterColumnCommands(UnicodeUpgradePending const& p)
    {
        std::vector<SqlAlterTableCommand> alterCommands;
        alterCommands.reserve(p.columns.size());
        for (auto const& c: p.columns)
            alterCommands.emplace_back(SqlAlterTableCommands::AlterColumn {
                .columnName = c.column,
                .columnType = c.intendedType,
                .nullable = c.nullable ? SqlNullable::Null : SqlNullable::NotNull,
            });
        return alterCommands;
    }

    /// @brief The command that re-adds the foreign key @p fk on its referencing table, naming the
    /// referenced table with its schema.
    [[nodiscard]] SqlAlterTableCommand AddForeignKeyCommand(SqlSchema::ForeignKeyConstraint const& fk)
    {
        return SqlAlterTableCommands::AddCompositeForeignKey {
            .columns = fk.foreignKey.columns,
            .referencedTableName = fk.primaryKey.table.table,
            .referencedColumns = fk.primaryKey.columns,
            .referencedSchemaName = fk.primaryKey.table.schema,
        };
    }

    /// @brief Flattens the pending upgrades into the column list the dependency scripter takes.
    [[nodiscard]] std::vector<::Lightweight::detail::ColumnToRetype> ColumnsToRetype(
        std::vector<UnicodeUpgradePending> const& pending)
    {
        auto columns = std::vector<::Lightweight::detail::ColumnToRetype> {};
        for (auto const& p: pending)
            for (auto const& c: p.columns)
                columns.push_back(::Lightweight::detail::ColumnToRetype {
                    .schema = p.key.schema, .table = p.key.table, .column = c.column });
        return columns;
    }

    /// @brief PostgreSQL path: drop the unit's foreign keys under their catalog names, alter the
    /// columns, recreate the keys from their catalog definitions, whoever created them.
    void ExecutePostgreSqlUpgrade(SqlStatement& stmt,
                                  SqlQueryFormatter const& formatter,
                                  std::vector<UnicodeUpgradePending> const& pending,
                                  ::Lightweight::detail::UnicodeUpgradeProgress& progress)
    {
        auto const foreignKeys = ::Lightweight::detail::ScriptPostgreSqlForeignKeys(stmt, ColumnsToRetype(pending));
        if (!foreignKeys.drop.empty())
            progress.UnitStep("drop dependent objects");
        for (auto const& sql: foreignKeys.drop)
            stmt.ExecuteDirect(sql).ConsumePendingResults();
        for (auto const index: std::views::iota(std::size_t { 0 }, pending.size()))
        {
            auto const& p = pending[index];
            progress.TableAltering(index);
            for (auto const& sql: formatter.AlterTable(p.key.schema, p.key.table, BuildAlterColumnCommands(p)))
                stmt.ExecuteDirect(sql).ConsumePendingResults();
            progress.TableAltered(index);
        }
        if (!foreignKeys.recreate.empty())
            progress.UnitStep("restore objects");
        for (auto const& sql: foreignKeys.recreate)
            stmt.ExecuteDirect(sql).ConsumePendingResults();
    }

    /// @brief Apply the cross-backend upgrade path. No supported dialect reaches it today: SQL Server,
    /// PostgreSQL and SQLite each have their own; it remains for a dialect added later.
    /// Per-unit sequence: drop the unit's affected FKs → alter its columns → re-add the FKs.
    /// Each step renders via the formatter so the in-tree `AlterTable` codegen is the
    /// single source of truth for the dialect's ALTER syntax.
    void ExecuteGenericUpgrade(SqlStatement& stmt,
                               SqlQueryFormatter const& formatter,
                               std::vector<UnicodeUpgradePending> const& pending,
                               ::Lightweight::detail::UnicodeUpgradeProgress& progress)
    {
        auto const execAlter =
            [&](std::string_view schema, std::string_view table, std::vector<SqlAlterTableCommand> const& commands) {
                if (commands.empty())
                    return;
                auto const sqls = formatter.AlterTable(schema, table, commands);
                for (auto const& sql: sqls)
                    stmt.ExecuteDirect(sql).ConsumePendingResults();
            };

        // A foreign key lives on its referencing table, also when it references the upgraded one.
        auto const foreignKeys = UnitForeignKeys(pending);
        if (!foreignKeys.empty())
            progress.UnitStep("drop dependent objects");
        for (auto const& fk: foreignKeys)
            execAlter(fk.foreignKey.table.schema,
                      fk.foreignKey.table.table,
                      { SqlAlterTableCommands::DropForeignKey { .columnName = fk.foreignKey.columns.front() } });
        for (auto const index: std::views::iota(std::size_t { 0 }, pending.size()))
        {
            auto const& p = pending[index];
            progress.TableAltering(index);
            execAlter(p.key.schema, p.key.table, BuildAlterColumnCommands(p));
            progress.TableAltered(index);
        }
        if (!foreignKeys.empty())
            progress.UnitStep("restore objects");
        for (auto const& fk: foreignKeys)
            execAlter(fk.foreignKey.table.schema, fk.foreignKey.table.table, { AddForeignKeyCommand(fk) });
    }

    /// @brief Union-find over the indexes `0 .. size - 1`.
    class DisjointSets
    {
      public:
        explicit DisjointSets(std::size_t size):
            _parent(size)
        {
            for (auto const index: std::views::iota(std::size_t { 0 }, size))
                _parent[index] = index;
        }

        /// The representative of the set holding @p index.
        [[nodiscard]] std::size_t Root(std::size_t index)
        {
            while (_parent[index] != index)
                index = _parent[index] = _parent[_parent[index]];
            return index;
        }

        /// Merges the sets holding @p first and @p second.
        void Join(std::size_t first, std::size_t second)
        {
            _parent[Root(first)] = Root(second);
        }

      private:
        std::vector<std::size_t> _parent;
    };

    /// @brief Groups @p pending into units that must change together: two pending tables share one
    /// when a live foreign key between them has an upgraded column on either side. The grouping
    /// reads the live keys, so it does not depend on which keys the foreign-key walk recorded.
    /// The units keep the order of their first table, and each unit keeps the order of @p pending.
    [[nodiscard]] std::vector<std::vector<UnicodeUpgradePending>> GroupIntoUnits(
        std::vector<UnicodeUpgradePending> const& pending, LiveSchemaIndex const& schema)
    {
        auto const tableOf = [](SqlSchema::FullyQualifiedTableName const& name) {
            return std::pair { name.schema, name.table };
        };
        auto indexByTable = std::map<std::pair<std::string, std::string>, std::size_t> {};
        auto upgradedColumns = std::set<std::tuple<std::string, std::string, std::string>> {};
        for (auto const index: std::views::iota(std::size_t { 0 }, pending.size()))
        {
            indexByTable.emplace(tableOf(pending[index].key), index);
            for (auto const& column: pending[index].columns)
                upgradedColumns.emplace(pending[index].key.schema, pending[index].key.table, column.column);
        }
        auto const upgraded = [&](SqlSchema::FullyQualifiedTableName const& table, std::vector<std::string> const& columns) {
            return std::ranges::any_of(columns, [&](auto const& column) {
                return upgradedColumns.contains({ table.schema, table.table, column });
            });
        };

        auto sets = DisjointSets { pending.size() };
        auto const join = [&](SqlSchema::ForeignKeyConstraint const& fk) {
            auto const from = indexByTable.find(tableOf(fk.foreignKey.table));
            auto const to = indexByTable.find(tableOf(fk.primaryKey.table));
            if (from == indexByTable.end() || to == indexByTable.end())
                return;
            if (upgraded(fk.foreignKey.table, fk.foreignKey.columns) || upgraded(fk.primaryKey.table, fk.primaryKey.columns))
                sets.Join(from->second, to->second);
        };
        for (auto const& p: pending)
        {
            for (auto const& fk: p.affectedFks)
                join(fk);
            if (auto const* live = schema.LiveTable(p.key.schema, p.key.table))
            {
                for (auto const& fk: live->foreignKeys)
                    join(fk);
                for (auto const& fk: live->externalForeignKeys)
                    join(fk);
            }
        }

        auto units = std::vector<std::vector<UnicodeUpgradePending>> {};
        auto unitByRoot = std::map<std::size_t, std::size_t> {};
        for (auto const index: std::views::iota(std::size_t { 0 }, pending.size()))
        {
            auto const [entry, added] = unitByRoot.try_emplace(sets.Root(index), units.size());
            if (added)
                units.emplace_back();
            units[entry->second].push_back(pending[index]);
        }
        return units;
    }

    /// @brief `schema.table` (or `table` without a schema), for messages.
    [[nodiscard]] std::string DisplayName(SqlSchema::FullyQualifiedTableName const& name)
    {
        return name.schema.empty() ? name.table : std::format("{}.{}", name.schema, name.table);
    }

    /// @brief Turns `ANSI_WARNINGS` on for its lifetime and restores the connection's
    /// configured setting afterwards (SQL Server only creates filtered indexes with it on).
    class ScopedAnsiWarnings
    {
      public:
        ScopedAnsiWarnings(SqlStatement& stmt, bool enable):
            _stmt { stmt },
            _active { enable }
        {
            if (_active)
                (void) _stmt.ExecuteDirect("SET ANSI_WARNINGS ON");
        }
        ~ScopedAnsiWarnings()
        {
            if (!_active)
                return;
            try
            {
                auto const truncating = _stmt.Connection().StringTruncationMode() == SqlStringTruncationMode::Truncate;
                (void) _stmt.ExecuteDirect(truncating ? "SET ANSI_WARNINGS OFF" : "SET ANSI_WARNINGS ON");
            }
            catch (SqlException const& e)
            {
                SqlLogger::GetLogger().OnWarning(std::format("could not restore ANSI_WARNINGS: {}", e.what()));
            }
        }
        ScopedAnsiWarnings(ScopedAnsiWarnings const&) = delete;
        ScopedAnsiWarnings(ScopedAnsiWarnings&&) = delete;
        ScopedAnsiWarnings& operator=(ScopedAnsiWarnings const&) = delete;
        ScopedAnsiWarnings& operator=(ScopedAnsiWarnings&&) = delete;

      private:
        SqlStatement& _stmt;
        bool _active;
    };

    /// @brief SQL Server upgrade path: drop every dependent object (scripted beforehand from
    /// the catalog), alter the columns, recreate the objects exactly. Runs inside the
    /// caller's transaction for one unit, so any failure rolls that unit back.
    void ExecuteUpgradeWithDependents(SqlStatement& stmt,
                                      SqlQueryFormatter const& formatter,
                                      std::vector<UnicodeUpgradePending> const& pending,
                                      ::Lightweight::detail::DependentObjectScript const& dependents,
                                      ::Lightweight::detail::UnicodeUpgradeProgress& progress)
    {
        if (!dependents.drop.empty())
            progress.UnitStep("drop dependent objects");
        for (auto const& sql: dependents.drop)
            stmt.ExecuteDirect(sql).ConsumePendingResults();
        for (auto const index: std::views::iota(std::size_t { 0 }, pending.size()))
        {
            auto const& p = pending[index];
            progress.TableAltering(index);
            for (auto const& sql: formatter.AlterTable(p.key.schema, p.key.table, BuildAlterColumnCommands(p)))
                stmt.ExecuteDirect(sql).ConsumePendingResults();
            progress.TableAltered(index);
        }
        if (!dependents.recreate.empty())
            progress.UnitStep("restore objects");
        auto const ansiWarnings = ScopedAnsiWarnings { stmt, dependents.needsAnsiWarnings };
        for (auto const& sql: dependents.recreate)
            stmt.ExecuteDirect(sql).ConsumePendingResults();
    }
} // namespace

namespace
{
    /// @brief The declared tables that have columns to widen, resolved to their live tables.
    /// @throws std::runtime_error when an ambiguous declared name has a holder with a column to widen.
    [[nodiscard]] std::vector<UnicodeUpgradePending> PlanUnicodeUpgrades(MigrationManager::PlanFoldingResult const& fold,
                                                                         SqlQueryFormatter const& formatter,
                                                                         LiveSchemaIndex const& schema)
    {
        auto pending = std::vector<UnicodeUpgradePending> {};
        for (auto const& folded: fold.creationOrder)
        {
            auto const resolution = schema.Resolve(folded.schema, folded.table);
            // An ambiguous name stops the upgrade only when one of its tables has something to widen.
            for (auto const* holder: resolution.ambiguous)
                if (ComputeUpgradeForTable(folded, fold.tables.at(folded), *holder, schema, formatter))
                    throw std::runtime_error(schema.AmbiguityMessage(folded.table, resolution.ambiguous));
            if (!resolution.table)
                continue;
            if (auto upgrade = ComputeUpgradeForTable(folded, fold.tables.at(folded), *resolution.table, schema, formatter))
                pending.push_back(std::move(*upgrade));
        }
        return pending;
    }

    /// @brief Fills the columns, foreign keys and units of @p result from the plan.
    void RecordUnicodeUpgradePlan(MigrationManager::UnicodeUpgradeResult& result,
                                  std::vector<UnicodeUpgradePending> const& pending,
                                  std::vector<std::vector<UnicodeUpgradePending>> const& units)
    {
        for (auto const& upgrade: pending)
        {
            for (auto const& c: upgrade.columns)
                result.columns.push_back(c);
            for (auto const& fk: upgrade.affectedFks)
                result.rebuiltForeignKeys.push_back(SqlCompositeForeignKeyConstraint {
                    .columns = fk.foreignKey.columns,
                    .referencedTableName = fk.primaryKey.table.table,
                    .referencedColumns = fk.primaryKey.columns,
                });
        }
        for (auto const& unit: units)
        {
            auto& tables = result.units.emplace_back();
            for (auto const& p: unit)
                tables.push_back(p.key);
        }
    }

    /// @brief Upgrades one unit in a transaction of its own and commits it.
    void UpgradeUnit(SqlStatement& stmt,
                     SqlQueryFormatter const& formatter,
                     std::vector<UnicodeUpgradePending> const& unit,
                     ::Lightweight::detail::UnicodeUpgradeProgress& progress)
    {
        auto& connection = stmt.Connection();
        auto const foreignKeysGuard = SqliteForeignKeysGuard { connection };
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        if (connection.ServerType() == SqlServerType::SQLITE)
            ExecuteSqliteUpgrade(connection, formatter, unit, progress);
        else if (connection.ServerType() == SqlServerType::POSTGRESQL)
            ExecutePostgreSqlUpgrade(stmt, formatter, unit, progress);
        else if (formatter.DistinguishesNarrowAndWideText())
            ExecuteUpgradeWithDependents(stmt,
                                         formatter,
                                         unit,
                                         ::Lightweight::detail::ScriptSqlServerDependentObjects(stmt, ColumnsToRetype(unit)),
                                         progress);
        else
            ExecuteGenericUpgrade(stmt, formatter, unit, progress);
        foreignKeysGuard.CheckForeignKeys();
        transaction.Commit();
    }

    /// @brief The tables of @p unit, comma-separated, for messages.
    [[nodiscard]] std::string UnitTables(std::vector<UnicodeUpgradePending> const& unit)
    {
        auto tables = std::string {};
        for (auto const& p: unit)
            tables += std::format("{}{}", tables.empty() ? "" : ", ", DisplayName(p.key));
        return tables;
    }

    /// @brief The error for unit @p index of @p units, failed with @p error: it keeps the cause's
    /// SQLSTATE and native error code and says what the units before it committed.
    [[nodiscard]] SqlMigration::UnicodeUpgradeUnitError UnitFailure(
        std::vector<std::vector<UnicodeUpgradePending>> const& units, std::size_t index, std::exception const& error)
    {
        auto info = SqlErrorInfo {};
        if (auto const* sqlError = dynamic_cast<SqlException const*>(&error))
            info = sqlError->info();
        else
            info.message = error.what();
        auto const committed = index == 0 ? std::string { "no unit was committed" }
                                          : std::format("the {} unit(s) before it are committed", index);
        info.message = std::format("unit {} of {} ({}) failed and was rolled back; {}, and a rerun continues with this "
                                   "one: {}",
                                   index + 1,
                                   units.size(),
                                   UnitTables(units[index]),
                                   committed,
                                   info.message);
        return { std::move(info), index + 1, units.size() };
    }
} // namespace

MigrationManager::UnicodeUpgradeResult MigrationManager::UnicodeUpgradeTables(ExecutionMode mode, ProgressTask* progressTask)
{
    auto nullTask = NullProgressTask {};
    auto progress = ::Lightweight::detail::UnicodeUpgradeProgress { progressTask != nullptr ? *progressTask : nullTask };

    try
    {
        UnicodeUpgradeResult result;
        result.wasDryRun = mode == ExecutionMode::DryRun;

        auto& dm = GetDataMapper();
        auto const& formatter = dm.Connection().QueryFormatter();
        auto const fold = FoldRegisteredMigrations(formatter);

        auto stmt = SqlStatement { dm.Connection() };
        auto const liveTables = SqlSchema::ReadAllTables(stmt, std::string {}, std::string {});

        auto const schema =
            LiveSchemaIndex { liveTables, fold, formatter.IdentifiersAreCaseInsensitive(), NameResolutionSchemas(stmt) };

        auto pendingPerTable = PlanUnicodeUpgrades(fold, formatter, schema);
        if (formatter.DistinguishesNarrowAndWideText())
            ForeignKeyJoinWalker { pendingPerTable, schema, formatter }.Run();

        auto const units = GroupIntoUnits(pendingPerTable, schema);
        RecordUnicodeUpgradePlan(result, pendingPerTable, units);

        // Where narrow and wide text are distinct types (SQL Server), the column change is
        // blocked by every key, constraint, index and statistic on the column: script them
        // from the whole catalog now, so a dry run can report them and a real run stops on an
        // object it cannot recreate before it changes anything.
        auto const scriptsDependents = formatter.DistinguishesNarrowAndWideText();
        if (scriptsDependents && !pendingPerTable.empty())
            result.rebuiltObjects =
                ::Lightweight::detail::ScriptSqlServerDependentObjects(stmt, ColumnsToRetype(pendingPerTable)).descriptions;

        auto unitProgress = std::vector<std::vector<::Lightweight::detail::UnicodeUpgradeTableProgress>> {};
        for (auto const& unit: units)
        {
            auto& tables = unitProgress.emplace_back();
            for (auto const& pending: unit)
                tables.push_back({ .name = DisplayName(pending.key),
                                   .rows = result.wasDryRun || progressTask == nullptr
                                               ? std::uint64_t { 0 }
                                               : ::Lightweight::detail::RowCountForProgress(dm.Connection(), pending.key),
                                   .columns = pending.columns.size() });
        }
        progress.Planned(std::move(unitProgress), mode);

        if (result.wasDryRun)
            return result;

        // One transaction per unit keeps the transaction log to one unit's worth of changes.
        for (auto const index: std::views::iota(std::size_t { 0 }, units.size()))
        {
            progress.BeginUnit(index);
            try
            {
                UpgradeUnit(stmt, formatter, units[index], progress);
            }
            catch (std::exception const& error)
            {
                throw UnitFailure(units, index, error);
            }
            progress.UnitCommitted();
            result.committedUnitCount = index + 1;
            Log(std::format("committed unit {} of {}: {}", index + 1, units.size(), UnitTables(units[index])));
            if (index + 1 < units.size() && progress.IsCancellationRequested())
            {
                result.wasCancelled = true;
                Log(std::format("cancelled after unit {} of {}; a later call continues with unit {}",
                                index + 1,
                                units.size(),
                                index + 2));
                break;
            }
        }
        return result;
    }
    catch (std::exception const& error)
    {
        progress.Failed(error.what());
        throw;
    }
}

MigrationManager::SchemaComparison MigrationManager::CompareWithDatabase() const
{
    return PlanDatabaseChanges().comparison;
}

MigrationManager::DatabaseChanges MigrationManager::PlanDatabaseChanges() const
{
    auto& connection = GetDataMapper().Connection();
    auto const& formatter = connection.QueryFormatter();
    auto const appliedIds = GetAppliedMigrationIds();

    auto applied = MigrationList {};
    auto pending = std::vector<MigrationTimestamp> {};
    for (auto const* migration: _migrations)
    {
        if (std::ranges::contains(appliedIds, migration->GetTimestamp()))
            applied.push_back(migration);
        else
            pending.push_back(migration->GetTimestamp());
    }
    auto const fold = FoldMigrations(formatter, applied, ChosenSchema());

    auto stmt = SqlStatement { connection };
    auto liveTables = SqlSchema::ReadAllTables(stmt, std::string {}, std::string {});
    auto const lockTables = formatter.AdvisoryLockOps().BookkeepingTableNames();
    std::erase_if(liveTables, [&](SqlSchema::Table const& table) {
        return table.name == "schema_migrations" || table.name == BackupRecordTableName
               || std::ranges::contains(lockTables, table.name);
    });

    auto const schema =
        LiveSchemaIndex { liveTables, fold, formatter.IdentifiersAreCaseInsensitive(), NameResolutionSchemas(stmt) };
    auto changes = ::Lightweight::detail::PlanSchemaChanges(fold, liveTables, schema, formatter);
    auto& result = changes.comparison;
    result.comparedMigrationCount = applied.size();
    result.pendingMigrations = std::move(pending);
    std::ranges::copy_if(appliedIds, std::back_inserter(result.unregisteredMigrations), [this](MigrationTimestamp id) {
        return GetMigration(id) == nullptr;
    });
    for (auto const& step: fold.dataSteps)
        if (std::holds_alternative<SqlRawSqlPlan>(step.element)
            && !std::ranges::contains(result.rawSqlMigrations, step.sourceTimestamp))
            result.rawSqlMigrations.push_back(step.sourceTimestamp);
    return changes;
}

MigrationStatus MigrationManager::GetMigrationStatus() const
{
    MigrationStatus status {};

    auto const appliedIds = GetAppliedMigrationIds();
    auto const pending = GetPending();
    auto const mismatches = VerifyChecksums();

    status.appliedCount = appliedIds.size();
    status.pendingCount = pending.size();
    status.mismatchCount = mismatches.size();
    status.totalRegistered = _migrations.size();

    // Count unknown applied migrations (applied but not in registered list)
    for (auto const& id: appliedIds)
    {
        if (!GetMigration(id))
        {
            ++status.unknownAppliedCount;
        }
    }

    return status;
}

} // namespace Lightweight::SqlMigration
