// SPDX-License-Identifier: Apache-2.0

#include "DataBinder/StdStringView.hpp"
#include "DataBinder/UnicodeConverter.hpp"
#include "Driver/Dispatch.hpp"
#include "SqlColumnText.hpp"
#include "SqlColumnTypeDefinitions.hpp"
#include "SqlError.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlSchema.hpp"
#include "SqlStatement.hpp"
#include "SqliteDeclaredTypes.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <exception>
#include <format>
#include <initializer_list>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace Lightweight::SqlSchema
{

using namespace std::string_literals;
using namespace std::string_view_literals;

using ::Lightweight::detail::GetNullableTextColumn;
using ::Lightweight::detail::GetTextColumn;
using ::Lightweight::detail::Utf8ToUtf16;

namespace
{
    /// Throws @c std::runtime_error naming @p call unless @p result is a success code.
    ///
    /// @param result The result of the driver call (a catalog call, or the execution of a catalog query).
    /// @param stmt The statement the call ran on; its diagnostics are reported.
    /// @param call The ODBC function called, or what the call does, prefixed to the message.
    void RequireStatementSuccess(SqlResult result, SqlStatement const& stmt, std::string_view call)
    {
        if (Succeeded(result)) [[likely]]
            return;

        throw std::runtime_error { std::format("{}: {}", call, stmt.LastError()) };
    }

    /// The SQL catalog to read when the driver of @p stmt has no catalog functions; nullptr when it has them. Asks the
    /// capability first and only then QueryFormatter() (null on MySQL/UNKNOWN).
    /// @throws SqlException NotSupportedByDriver(driver, "catalog access") when the driver has no catalog functions and
    ///         the dialect no SQL catalog.
    SqlCatalogQueries const* SqlCatalogOf(SqlStatement const& stmt)
    {
        if (Driver::HasCatalogFunctions(stmt.DriverId()))
            return nullptr;
        if (auto const* catalog = stmt.Connection().QueryFormatter().CatalogQueries())
            return catalog;
        throw SqlException(Driver::NotSupportedByDriver(stmt.DriverId(), "catalog access"));
    }

    /// Opens @p query's result set on @p stmt with @p parameters bound as text; the counterpart of an ODBC catalog call.
    ///
    /// Like the catalog call, it leaves the result set pending on @p stmt for a @c SqlResultCursor to read, and reports
    /// a failure by its result, the diagnostics kept on @p stmt.
    ///
    /// It deliberately skips what @c SqlStatement::Execute() adds around the execution: no @c OnExecute logger or
    /// statistics event (a trace shows only the Prepare), and no current-session check of its own (the Prepare replaces
    /// the handle of an ended session).
    /// @param stmt The statement to open the result set on.
    /// @param query One of the texts of the dialect's @c SqlCatalogQueries.
    /// @param parameters The values of the query's parameters, in order; they outlive the call, so the execution.
    /// @return The result of the execution; @c Error when the query could not be prepared.
    SqlResult OpenSqlCatalog(SqlStatement& stmt, std::string_view query, std::initializer_list<std::string_view> parameters)
    {
        try
        {
            stmt.Prepare(query);
        }
        catch (SqlException const&)
        {
            return SqlResult::Error; // the diagnostics stay on stmt, as after a failed catalog call
        }
        auto index = SqlColumnIndex { 0 };
        for (auto const& parameter: parameters)
        {
            ++index;
            auto const result = stmt.VisitDriver(
                "catalog access", [&](auto& handle) { return Driver::BindInputParameter(handle, index, parameter, stmt); });
            if (!Succeeded(result))
                return result;
        }
        // Executed on the driver, not through SqlStatement::Execute(), whose cursor would close the result set: the
        // caller reads it with a cursor of its own, as after a catalog call. Execute is the driver's, found by ADL.
        return stmt.VisitDriver("catalog access", [](auto& handle) { return Execute(handle); });
    }

    /// The schema the SQL catalog @p catalog reads for the requested @p schema: it, or the catalog's default when empty.
    /// @param catalog The SQL catalog of the dialect.
    /// @param schema The requested schema; empty for the default.
    /// @return The schema the catalog's texts are given.
    std::string_view CatalogSchema(SqlCatalogQueries const& catalog, std::string_view schema) noexcept
    {
        return schema.empty() ? catalog.defaultSchema : schema;
    }

    /// The catalog text @p text with its schema identifier placeholder @c {0} replaced by @p schema, quoted as an
    /// identifier.
    /// @param text One of the texts of the dialect's @c SqlCatalogQueries.
    /// @param schema The schema the text reads.
    /// @return The text to prepare.
    std::string CatalogText(std::string_view text, std::string_view schema)
    {
        auto const quotedSchema = SqlQueryFormatter::QuoteIdentifier(schema);
        return std::vformat(text, std::make_format_args(quotedSchema));
    }

    /// Whether the connection of @p stmt has the schema @p schema that the SQL catalog @p catalog would read; a schema
    /// that is not there holds no table, so its reads are empty rather than failed statements.
    /// @param stmt The statement whose connection is asked (on a statement of its own).
    /// @param catalog The SQL catalog of the dialect.
    /// @param schema The requested schema; empty for the catalog's default, which is always there.
    /// @return @c true when the schema is there.
    bool CatalogHasSchema(SqlStatement& stmt, SqlCatalogQueries const& catalog, std::string_view schema)
    {
        if (schema.empty())
            return true;
        auto schemaStmt = SqlStatement { stmt.Connection() };
        RequireStatementSuccess(
            OpenSqlCatalog(schemaStmt, catalog.schemaNamed, { schema }), schemaStmt, "reading the schemas");
        auto cursor = SqlResultCursor(schemaStmt);
        return cursor.FetchRow();
    }

    template <typename A, typename B>
    std::tuple<std::vector<A>, std::vector<B>> Unzip(std::vector<std::pair<A, B>> const& zippedList)
    {
        auto first = std::vector<A>();
        auto second = std::vector<B>();
        first.reserve(zippedList.size());
        second.reserve(zippedList.size());
        for (auto const& [a, b]: zippedList)
        {
            first.emplace_back(a);
            second.emplace_back(b);
        }
        return { std::move(first), std::move(second) };
    }

    using detail::TableWithSchema;

    /// Maps a dialect-specific floating-point type name onto the `SqlColumnTypeDefinitions::Real`
    /// precision the column must report, so `CxxModelPrinter` emits the correctly-sized C++ type
    /// (`float` for precision 24, `double` for precision 53).
    struct FloatTypeNameMapping
    {
        std::string_view dialectTypeName;
        SqlColumnTypeDefinitions::Real columnType;
    };

    /// What a 4-byte float column reports: what `MakeColumnTypeFromNative` maps `SQL_REAL` onto.
    constexpr auto SinglePrecisionReal = SqlColumnTypeDefinitions::Real { .precision = 24 };

    /// What an 8-byte float column reports: what `MakeColumnTypeFromNative` maps `SQL_DOUBLE` onto.
    constexpr auto DoublePrecisionReal = SqlColumnTypeDefinitions::Real { .precision = 53 };

    /// Floating-point dialect type names whose driver-reported width must be overridden.
    ///
    /// SQLite stores every `REAL` in 8 bytes, so its `float`/`real` columns are widened to `double`.
    /// MS SQL Server columns never reach this table: their true width comes from @ref MssqlFloatPrecision.
    /// PostgreSQL names its types `float4` (4-byte) and `float8` (8-byte) instead, and reports each width truthfully.
    constexpr auto FloatTypeNameMappings = std::array {
        FloatTypeNameMapping { .dialectTypeName = "float"sv, .columnType = DoublePrecisionReal },
        FloatTypeNameMapping { .dialectTypeName = "FLOAT"sv, .columnType = DoublePrecisionReal },
        FloatTypeNameMapping { .dialectTypeName = "real"sv, .columnType = DoublePrecisionReal },
        FloatTypeNameMapping { .dialectTypeName = "REAL"sv, .columnType = DoublePrecisionReal },
        FloatTypeNameMapping { .dialectTypeName = "float4"sv, .columnType = SinglePrecisionReal },
        FloatTypeNameMapping { .dialectTypeName = "float8"sv, .columnType = DoublePrecisionReal },
    };

    /// Dialect type names that denote a GUID although the driver reports them as something else.
    ///
    /// SQLite has no GUID type: the formatter declares such columns as `GUID`, which SQLite's type
    /// affinity rules accept as an arbitrary name and sqlite3odbc reports as an unsized `SQL_VARCHAR`.
    /// MS SQL Server (`uniqueidentifier`) and PostgreSQL (`uuid`) report `SQL_GUID` truthfully.
    constexpr auto GuidTypeNames = std::array { "GUID"sv, "guid"sv };

    /// Dialect type names that never carry a declared length, so their reported size is not one.
    ///
    /// PostgreSQL's `bytea` has no length modifier. psqlodbc reports its COLUMN_SIZE as "unknown",
    /// spelled -4 by psqlodbc 18.0.6 and 2147483647 by 18.0.8.
    constexpr auto UnsizedTypeNames = std::array { "bytea"sv };

    /// Maps the precision of an MS SQL Server `float(n)` column onto the width it is stored with.
    ///
    /// @param declaredPrecision The precision `n`, as reported by `sys.columns` or `SQLColumns`.
    /// @return 24 for `float(1)` to `float(24)`, which are stored as the 4-byte `real`; 53 otherwise,
    ///         including an unknown precision of 0, so a missing width never narrows the column.
    constexpr std::size_t MssqlFloatPrecision(std::size_t declaredPrecision) noexcept
    {
        return declaredPrecision >= 1 && declaredPrecision <= 24 ? 24 : 53;
    }

    /// Looks up @p dialectTypeName in @ref FloatTypeNameMappings.
    ///
    /// @return The column type to report, or @c std::nullopt if @p dialectTypeName is not one of
    ///         the floating-point type names that need the fixup.
    constexpr std::optional<SqlColumnTypeDefinition> LookupFloatColumnType(std::string_view dialectTypeName)
    {
        // Scanned rather than looked up with std::ranges::find on purpose: libstdc++ spells
        // std::array's iterator as a raw pointer, so readability-qualified-auto demands `auto const*`
        // for the result - which then fails to compile against MSVC's class-type iterator.
        for (auto const& entry: FloatTypeNameMappings)
            if (entry.dialectTypeName == dialectTypeName)
                return entry.columnType;
        return std::nullopt;
    }

    /// Tells whether a column that @c SQLColumns describes on MS SQL Server is @c text, @c ntext or @c image.
    ///
    /// The ODBC long types identify them, which also catches an alias type such as
    /// `CREATE TYPE note FROM text`, reported under the alias's name. Current drivers report the `(max)`
    /// types as the plain @c SQL_VARCHAR family, but the in-box @c {SQL Server} driver reports them as
    /// long types too, under their own names, so those names are excluded.
    ///
    /// @param type The type the column's @c DATA_TYPE stands for (see Driver::CatalogColumnType()).
    /// @param typeName The column's @c TYPE_NAME.
    /// @return @c true for a legacy large-object column.
    constexpr bool IsMssqlLegacyLobColumn(SqlResultColumnType type, std::string_view typeName) noexcept
    {
        return IsLongDataType(type) && typeName != "varchar"sv && typeName != "nvarchar"sv && typeName != "varbinary"sv;
    }

    /// Reads the search-pattern escape of the catalog functions of the driver @p stmt's connection runs on.
    ///
    /// @return The escape, or an empty string when the driver does not report it.
    /// @throws SqlException on a driver without catalog functions.
    std::string DriverSearchPatternEscape(SqlStatement const& stmt)
    {
        auto escape = Driver::SearchPatternEscape(stmt.Connection().DriverHandle());
        if (!escape)
            throw SqlException(std::move(escape.error()));
        return std::move(*escape);
    }

    /// Sets the @c legacyLob flag of @p type, if its kind of column type has one.
    ///
    /// @param type The column type to mark.
    void MarkAsLegacyLob(SqlColumnTypeDefinition& type) noexcept
    {
        if (auto* const varchar = std::get_if<SqlColumnTypeDefinitions::Varchar>(&type))
            varchar->legacyLob = true;
        else if (auto* const nvarchar = std::get_if<SqlColumnTypeDefinitions::NVarchar>(&type))
            nvarchar->legacyLob = true;
        else if (auto* const varbinary = std::get_if<SqlColumnTypeDefinitions::VarBinary>(&type))
            varbinary->legacyLob = true;
    }

    /// Calls @c SQLTables for the tables of @p database and @p schema, narrowed to the
    /// @p tableName search pattern when given.
    ///
    /// @p schema is a schema name, not a pattern: SQLTables reads its argument as a search pattern, so
    /// '_' and '%' are escaped with the driver's escape, and a schema "a_b" does not also list the tables
    /// of "aXb". A driver without an escape gets the name as it is.
    SqlResult CallSqlTables(SqlStatement& stmt,
                            std::string_view database,
                            std::string_view schema,
                            std::optional<std::string_view> tableName)
    {
        if (auto const* catalog = SqlCatalogOf(stmt))
        {
            auto const pattern = tableName.value_or(std::string_view {});
            auto const catalogSchema = CatalogSchema(*catalog, schema);
            return pattern.empty() ? OpenSqlCatalog(stmt, CatalogText(catalog->tables, catalogSchema), {})
                                   : OpenSqlCatalog(stmt, CatalogText(catalog->tablesLike, catalogSchema), { pattern });
        }
        auto const escape = DriverSearchPatternEscape(stmt);
        auto const schemaPattern = detail::EscapeSearchPattern(schema, escape).value_or(std::string { schema });
        return Driver::OpenCatalog(stmt.DriverHandle(),
                                   { .kind = Driver::SqlCatalogRequest::Kind::Tables,
                                     .catalog = database,
                                     .schema = schemaPattern,
                                     .table = tableName.value_or(std::string_view {}),
                                     .foreignCatalog = {},
                                     .foreignSchema = {},
                                     .foreignTable = {},
                                     .uniqueOnly = false,
                                     .wideText = stmt.Connection().AcceptsWideQueryText() });
    }

    /// Tells whether two catalog names are the same, ignoring ASCII letter case: a case-insensitive
    /// DBMS reports a name in its own spelling, a case-sensitive one matched it exactly already.
    /// @param a A name.
    /// @param b Another name.
    /// @return Whether they are equal, ignoring ASCII letter case.
    [[nodiscard]] bool SameCatalogName(std::string_view a, std::string_view b) noexcept
    {
        return std::ranges::equal(a, b, [](char x, char y) {
            return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
        });
    }

    /// Reads the user tables of the @c SQLTables result pending on @p stmt.
    /// @param schema The schema asked for, or empty for any: a row of another schema, which a search
    ///               pattern holding a wildcard for the escape character also matches, is left out.
    std::vector<TableWithSchema> FetchTables(SqlStatement& stmt, std::string_view schema)
    {
        auto result = std::vector<TableWithSchema>();
        auto cursor = SqlResultCursor(stmt);
        while (cursor.FetchRow())
        {
            auto schemaOpt = GetNullableTextColumn(cursor, 2);
            auto nameOpt = GetNullableTextColumn(cursor, 3);
            auto typeOpt = GetNullableTextColumn(cursor, 4);
            if (!nameOpt)
                continue;

            auto const schemaName = schemaOpt.value_or("");
            auto const& name = *nameOpt;
            auto const type = typeOpt.value_or("");

            if (schemaName == "sys" || schemaName == "INFORMATION_SCHEMA")
                continue;
            if (!schema.empty() && !SameCatalogName(schemaName, schema))
                continue;

            if (type == "TABLE" || type == "BASE TABLE")
                result.emplace_back(TableWithSchema { .schema = schemaName, .name = name });
        }

        return result;
    }

    /// Whether the connection of @p stmt can read the tables of @p schema: through catalog functions always (they read a
    /// schema that is not there as empty); through the SQL catalog when the schema is there, since its texts name the
    /// schema and would fail on one that is not.
    /// @param stmt The statement whose connection is asked.
    /// @param schema The schema; empty for the default, which is always there.
    /// @return @c false when the schema is not there, so that it holds no table.
    bool HasReadableSchema(SqlStatement& stmt, std::string_view schema)
    {
        auto const* catalog = SqlCatalogOf(stmt);
        return !catalog || CatalogHasSchema(stmt, *catalog, schema);
    }

    /// Lists the user tables of @p database and @p schema, which @ref HasReadableSchema has found readable.
    ///
    /// @param tablePattern When given, passed to @c SQLTables as the @c TableName search pattern.
    std::vector<TableWithSchema> AllTablesOfReadableSchema(SqlStatement& stmt,
                                                           std::string_view database,
                                                           std::string_view schema,
                                                           std::optional<std::string_view> tablePattern = std::nullopt)
    {
        auto const* catalog = SqlCatalogOf(stmt);
        RequireStatementSuccess(CallSqlTables(stmt, database, schema, tablePattern),
                                stmt,
                                catalog ? "reading the catalog's tables" : "SQLTables");
        // A catalog read through SQL reads the one schema asked for, not a search pattern: nothing to filter.
        return FetchTables(stmt, catalog ? std::string_view {} : schema);
    }

    /// Lists the user tables of @p database and @p schema; none for a schema that is not there.
    ///
    /// @param tablePattern When given, passed to @c SQLTables as the @c TableName search pattern.
    std::vector<TableWithSchema> AllTables(SqlStatement& stmt,
                                           std::string_view database,
                                           std::string_view schema,
                                           std::optional<std::string_view> tablePattern = std::nullopt)
    {
        if (!HasReadableSchema(stmt, schema))
            return {};
        return AllTablesOfReadableSchema(stmt, database, schema, tablePattern);
    }

    /// Reads the search-pattern escape string of the connection @p stmt runs on.
    ///
    /// @return The value, or an empty string when the driver does not report it.
    std::string SearchPatternEscape(SqlStatement& stmt)
    {
        if (auto const* catalog = SqlCatalogOf(stmt))
            return std::string { catalog->searchPatternEscape };
        return DriverSearchPatternEscape(stmt);
    }

    /// SQLite-specific path: the SQLite ODBC driver does not populate FK_NAME (column 12 of
    /// SQLForeignKeys), so two distinct FK constraints between the same pair of tables
    /// collapse into one entry — see the FK_NAME-keyed grouping below. PRAGMA
    /// foreign_key_list returns each constraint with a stable `id` we can use as a
    /// synthetic name. Only used for the "FKs originating from `table`" lookup, which is
    /// what the schema reader needs per table.
    ///
    /// Without catalog functions (the native driver) the SQL catalog's @c outgoingForeignKeys reads the same rows with
    /// the names bound, and the referenced table is named in the schema read: SQLite foreign keys never cross databases.
    /// Through the SQLite ODBC driver the PRAGMA quotes the names into its text, and the referenced table has no schema.
    [[nodiscard]] std::vector<ForeignKeyConstraint> AllForeignKeysFromSqlite(SqlStatement& stmt,
                                                                             FullyQualifiedTableName const& table)
    {
        auto const* catalog = SqlCatalogOf(stmt);
        auto const cursorOverRows = [&] {
            if (catalog)
            {
                RequireStatementSuccess(OpenSqlCatalog(stmt,
                                                       catalog->outgoingForeignKeys,
                                                       { table.table, CatalogSchema(*catalog, table.schema) }),
                                        stmt,
                                        "reading the catalog's foreign keys");
                return SqlResultCursor(stmt);
            }
            auto query = !table.schema.empty() ? std::format(R"(PRAGMA {}.foreign_key_list({}))",
                                                             SqlQueryFormatter::QuoteIdentifier(table.schema),
                                                             SqlQueryFormatter::QuoteIdentifier(table.table))
                                               : std::format(R"(PRAGMA foreign_key_list({}))",
                                                             SqlQueryFormatter::QuoteIdentifier(table.table));
            return stmt.ExecuteDirect(query);
        };
        auto const referencedSchema = catalog ? table.schema : std::string {};
        auto cursor = cursorOverRows();

        // Group rows by `id` (column 1) — each unique id is one FK constraint.
        struct Row
        {
            int seq {};
            std::string fkColumn;
            std::string pkColumn;
            std::string targetTable;
        };
        auto byId = std::map<int, std::vector<Row>> {};
        auto idOrder = std::vector<int> {};
        while (cursor.FetchRow())
        {
            // 0 id, 1 seq, 2 table, 3 from, 4 to, 5 on_update, 6 on_delete, 7 match
            auto const id = cursor.GetColumn<int>(1);
            auto row = Row {
                .seq = cursor.GetColumn<int>(2),
                .fkColumn = GetTextColumn(cursor, 4),
                .pkColumn = GetTextColumn(cursor, 5),
                .targetTable = GetTextColumn(cursor, 3),
            };
            if (!byId.contains(id))
                idOrder.push_back(id);
            byId[id].push_back(std::move(row));
        }

        auto result = std::vector<ForeignKeyConstraint> {};
        result.reserve(idOrder.size());
        for (auto const id: idOrder)
        {
            auto rows = std::move(byId.at(id));
            std::ranges::sort(rows, [](Row const& a, Row const& b) { return a.seq < b.seq; });
            auto fk = ForeignKeyConstraint {
                .foreignKey = { .table = table, .columns = {} },
                .primaryKey = {
                    .table = FullyQualifiedTableName {
                        .catalog = {},
                        .schema = referencedSchema,
                        .table = rows.front().targetTable,
                    },
                    .columns = {},
                },
            };
            for (auto& row: rows)
            {
                fk.foreignKey.columns.push_back(std::move(row.fkColumn));
                fk.primaryKey.columns.push_back(std::move(row.pkColumn));
            }
            result.push_back(std::move(fk));
        }
        return result;
    }

    std::vector<ForeignKeyConstraint> AllForeignKeys(SqlStatement& stmt,
                                                     FullyQualifiedTableName const& primaryKey,
                                                     FullyQualifiedTableName const& foreignKey)
    {
        // SQLite ODBC's SQLForeignKeys does not return FK_NAME, so distinct FKs between the
        // same table pair collapse. Use PRAGMA foreign_key_list when querying outbound FKs
        // (the case the table reader uses).
        if (stmt.Connection().ServerType() == SqlServerType::SQLITE && primaryKey.table.empty() && !foreignKey.table.empty())
        {
            return AllForeignKeysFromSqlite(stmt, foreignKey);
        }

        // Without catalog functions only the incoming direction gets here: the outgoing one took the PRAGMA path above.
        auto const* catalog = SqlCatalogOf(stmt);
        auto const sqlResult =
            catalog ? OpenSqlCatalog(stmt,
                                     CatalogText(catalog->foreignKeysTo, CatalogSchema(*catalog, primaryKey.schema)),
                                     { primaryKey.table, CatalogSchema(*catalog, primaryKey.schema) })
                    : Driver::OpenCatalog(stmt.DriverHandle(),
                                          { .kind = Driver::SqlCatalogRequest::Kind::ForeignKeys,
                                            .catalog = primaryKey.catalog,
                                            .schema = primaryKey.schema,
                                            .table = primaryKey.table,
                                            .foreignCatalog = foreignKey.catalog,
                                            .foreignSchema = foreignKey.schema,
                                            .foreignTable = foreignKey.table,
                                            .uniqueOnly = false,
                                            .wideText = stmt.Connection().AcceptsWideQueryText() });

        if (!Succeeded(sqlResult))
            throw std::runtime_error(std::format(
                "{} failed: {}", catalog ? "reading the catalog's foreign keys" : "SQLForeignKeys", stmt.LastError()));

        // The SQL catalog reports no schema; SQLite foreign keys never cross databases, so both tables of a key to a
        // table of a named schema are in that schema.
        auto const keySchema = catalog ? primaryKey.schema : std::string {};
        auto const inKeySchema = [&](FullyQualifiedTableName name) {
            if (name.schema.empty())
                name.schema = keySchema;
            return name;
        };

        // ODBC SQLForeignKeys should return at least 14 columns per the spec.
        // However, some drivers (e.g., MS SQL ODBC Driver 18 in certain environments) may
        // return fewer columns. We need at least 9 columns (KEY_SEQ) to process foreign keys.
        auto cursor = SqlResultCursor(stmt);
        constexpr size_t MinRequiredColumns = 9;
        auto const numColumns = cursor.NumColumnsAffected();
        if (numColumns < MinRequiredColumns)
            return {}; // Driver didn't return expected columns, return empty result

        // Group rows that belong to the same constraint. ODBC SQLForeignKeys returns one row
        // per (constraint, column-position) tuple — composite keys span multiple rows. The
        // grouping key must include the constraint name (FK_NAME, column 12), otherwise two
        // separate FKs that happen to point between the same pair of tables (e.g.
        // `ASPHALT.BINDEMITTEL_NR -> BINDEMITTEL` and `ASPHALT.BINDEMITTEL2_NR -> BINDEMITTEL`)
        // collapse into one and the second overwrites the first at sequence number 1.
        struct ConstraintKey
        {
            std::string fkName;
            FullyQualifiedTableName fkTable;
            FullyQualifiedTableName pkTable;
            bool operator<(ConstraintKey const& other) const noexcept
            {
                return std::tie(fkName, fkTable, pkTable) < std::tie(other.fkName, other.fkTable, other.pkTable);
            }
        };
        using ColumnList = std::vector<std::pair<std::string /*fk*/, std::string /*pk*/>>;
        auto constraints = std::map<ConstraintKey, ColumnList> {};
        // Track insertion order so the result preserves the driver-reported order rather than
        // the lexical order of constraint names.
        auto constraintOrder = std::vector<ConstraintKey> {};
        auto seen = std::set<ConstraintKey> {};
        while (cursor.FetchRow())
        {
            auto primaryKeyTable = FullyQualifiedTableName {
                .catalog = GetNullableTextColumn(cursor, 1).value_or(""),
                .schema = GetNullableTextColumn(cursor, 2).value_or(""),
                .table = GetNullableTextColumn(cursor, 3).value_or(""),
            };
            auto pkColumnName = GetNullableTextColumn(cursor, 4).value_or("");
            auto foreignKeyTable = FullyQualifiedTableName {
                .catalog = GetNullableTextColumn(cursor, 5).value_or(""),
                .schema = GetNullableTextColumn(cursor, 6).value_or(""),
                .table = GetNullableTextColumn(cursor, 7).value_or(""),
            };
            auto foreignKeyColumn = GetNullableTextColumn(cursor, 8).value_or("");
            auto const sequenceNumber = static_cast<size_t>(cursor.GetNullableColumn<int16_t>(9).value_or(1));
            // FK_NAME is column 12 in the ODBC spec; some drivers may not expose it.
            auto fkName = numColumns >= 12 ? GetNullableTextColumn(cursor, 12).value_or("") : std::string {};
            auto key = ConstraintKey {
                .fkName = std::move(fkName),
                .fkTable = inKeySchema(std::move(foreignKeyTable)),
                .pkTable = inKeySchema(std::move(primaryKeyTable)),
            };
            if (seen.insert(key).second)
                constraintOrder.push_back(key);
            ColumnList& keyColumns = constraints[key];
            if (sequenceNumber > keyColumns.size())
                keyColumns.resize(sequenceNumber);
            keyColumns[sequenceNumber - 1] = { std::move(foreignKeyColumn), std::move(pkColumnName) };
        }

        auto result = std::vector<ForeignKeyConstraint> {};
        result.reserve(constraintOrder.size());
        for (auto const& key: constraintOrder)
        {
            auto const& columns = constraints.at(key);
            auto const [fromColumns, toColumns] = Unzip(columns);
            result.emplace_back(ForeignKeyConstraint {
                .foreignKey = {
                    .table = key.fkTable,
                    .columns = fromColumns,
                },
                .primaryKey = {
                    .table = key.pkTable,
                    .columns = toColumns,
                },
            });
        }
        return result;
    }

    /// Reads the column defaults of @p table as the table declares them, where the formatter names a
    /// query for that (see SqlQueryFormatter::DeclaredColumnDefaultsQuery()).
    /// @param stmt A statement of the connection.
    /// @param schema The table's schema, or empty.
    /// @param table The table.
    /// @return Each column's declared default (empty for none); empty when the dialect needs no query.
    std::map<std::string, std::string> ReadDeclaredColumnDefaults(SqlStatement& stmt,
                                                                  std::string_view schema,
                                                                  std::string_view table)
    {
        auto defaults = std::map<std::string, std::string> {};
        auto const query = stmt.Connection().QueryFormatter().DeclaredColumnDefaultsQuery(schema, table);
        if (query.empty())
            return defaults;
        auto defaultsStmt = SqlStatement { stmt.Connection() };
        auto cursor = defaultsStmt.ExecuteDirect(query);
        while (cursor.FetchRow())
        {
            auto name = GetTextColumn(cursor, 1);
            defaults.emplace(std::move(name), GetNullableTextColumn(cursor, 2).value_or(""));
        }
        return defaults;
    }

    /// Reads the primary key of a SQLite table from rows in the layout of @c PRAGMA table_info.
    /// @param cursor The rows: 2 name, 6 position in the primary key (1-based, 0 for none).
    /// @return The primary-key columns, in key order.
    std::vector<std::string> SqlitePrimaryKeys(SqlResultCursor& cursor)
    {
        std::vector<std::pair<int, std::string>> pkCols;
        while (cursor.FetchRow())
        {
            // cid, name, type, notnull, dflt_value, pk
            auto name = GetTextColumn(cursor, 2);
            auto pkInfo = cursor.GetColumn<int>(6);
            if (pkInfo > 0)
                pkCols.emplace_back(pkInfo, name);
        }
        std::ranges::sort(pkCols, [](auto const& a, auto const& b) { return a.first < b.first; });

        std::vector<std::string> sortedKeys;
        sortedKeys.reserve(pkCols.size());
        for (auto const& [index, name]: pkCols)
            sortedKeys.push_back(name);

        return sortedKeys;
    }

    std::vector<std::string> AllPrimaryKeys(SqlStatement& stmt, FullyQualifiedTableName const& table)
    {
        std::vector<std::string> keys;
        std::vector<size_t> sequenceNumbers;

        if (auto const* catalog = SqlCatalogOf(stmt))
        {
            // Without catalog functions (the native driver): the same rows as PRAGMA table_info, the names bound.
            RequireStatementSuccess(
                OpenSqlCatalog(stmt, catalog->primaryKeyColumns, { table.table, CatalogSchema(*catalog, table.schema) }),
                stmt,
                "reading the catalog's primary keys");
            auto cursor = SqlResultCursor(stmt);
            return SqlitePrimaryKeys(cursor);
        }
        if (stmt.Connection().ServerType() == SqlServerType::SQLITE)
        {
            // SQLite ODBC driver might return incorrect KEY_SEQ. Use PRAGMA table_info instead.
            std::string query;
            if (!table.schema.empty())
                query = std::format("PRAGMA {}.table_info({})",
                                    SqlQueryFormatter::QuoteIdentifier(table.schema),
                                    SqlQueryFormatter::QuoteIdentifier(table.table));
            else
                query = std::format("PRAGMA table_info({})", SqlQueryFormatter::QuoteIdentifier(table.table));

            auto cursor = stmt.ExecuteDirect(query);
            return SqlitePrimaryKeys(cursor);
        }
        auto const sqlResult = Driver::OpenCatalog(stmt.DriverHandle(),
                                                   { .kind = Driver::SqlCatalogRequest::Kind::PrimaryKeys,
                                                     .catalog = table.catalog,
                                                     .schema = table.schema,
                                                     .table = table.table,
                                                     .foreignCatalog = {},
                                                     .foreignSchema = {},
                                                     .foreignTable = {},
                                                     .uniqueOnly = false,
                                                     .wideText = stmt.Connection().AcceptsWideQueryText() });
        if (!Succeeded(sqlResult))
            throw std::runtime_error(std::format("SQLPrimaryKeys failed: {}", stmt.LastError()));

        auto cursor = SqlResultCursor(stmt);
        while (cursor.FetchRow())
        {
            keys.emplace_back(GetNullableTextColumn(cursor, 4).value_or(""));
            sequenceNumbers.emplace_back(cursor.GetNullableColumn<int16_t>(5).value_or(0));
        }

        std::vector<std::string> sortedKeys;
        sortedKeys.resize(keys.size());
        for (size_t i = 0; i < keys.size(); ++i)
        {
            if (sequenceNumbers[i] > 0 && sequenceNumbers[i] <= sortedKeys.size())
                sortedKeys.at(sequenceNumbers[i] - 1) = keys[i];
        }

        // Clean up empty entries if sequenceNumbers were non-contiguous or invalid (defensive)
        std::erase_if(sortedKeys, [](auto const& s) { return s.empty(); });

        return sortedKeys;
    }

    std::vector<std::string> AllUniqueColumns(SqlStatement& stmt, FullyQualifiedTableName const& table)
    {
        auto const* catalog = SqlCatalogOf(stmt);
        auto const sqlResult =
            catalog ? OpenSqlCatalog(stmt, catalog->uniqueStatistics, { table.table, CatalogSchema(*catalog, table.schema) })
                    : Driver::OpenCatalog(stmt.DriverHandle(),
                                          { .kind = Driver::SqlCatalogRequest::Kind::Statistics,
                                            .catalog = table.catalog,
                                            .schema = table.schema,
                                            .table = table.table,
                                            .foreignCatalog = {},
                                            .foreignSchema = {},
                                            .foreignTable = {},
                                            .uniqueOnly = true,
                                            .wideText = stmt.Connection().AcceptsWideQueryText() });

        if (!Succeeded(sqlResult))
            return {}; // Ignore errors or throw? Safest to ignore for now as some drivers might not support it fully.

        // ODBC SQLStatistics should return at least 13 columns per the spec.
        // However, some drivers (e.g., MS SQL ODBC Driver 18 in certain environments) may
        // return fewer columns. We need at least 9 columns (COLUMN_NAME) to process unique columns.
        auto cursor = SqlResultCursor(stmt);
        constexpr size_t MinRequiredColumns = 9;
        auto const numColumns = cursor.NumColumnsAffected();
        if (numColumns < MinRequiredColumns)
            return {}; // Driver didn't return expected columns, return empty result

        std::map<std::string, std::vector<std::string>> uniqueIndices;

        while (cursor.FetchRow())
        {
            // Col 6: INDEX_NAME
            // Col 9: COLUMN_NAME
            auto indexName = GetNullableTextColumn(cursor, 6).value_or("");
            auto columnName = GetNullableTextColumn(cursor, 9).value_or("");
            if (!indexName.empty() && !columnName.empty())
                uniqueIndices[indexName].push_back(columnName);
        }

        std::vector<std::string> uniqueColumns;
        for (auto const& [name, cols]: uniqueIndices)
        {
            if (cols.size() == 1)
                uniqueColumns.push_back(cols[0]);
        }
        return uniqueColumns;
    }

    /// Executes @p query on @p stmt with @p names bound, in order, as @c NVARCHAR(128) parameters.
    ///
    /// Bound rather than inlined, and at the full width of @c sysname rather than at each name's
    /// length: SQL Server keys its plan cache on the query text and the parameter declarations, so
    /// the catalog query is compiled once instead of once for every table it is asked about.
    ///
    /// @param stmt  A statement that runs only this query. @c Prepare() skips @c SQLPrepare for a
    ///              handle it believes still holds the text, but a catalog function run on the handle
    ///              in between (@c SQLTables, @c SQLPrimaryKeys, ...) unprepares it behind its back.
    /// @param names UTF-8 names; bound as UTF-16, so the driver does no code-page conversion.
    [[nodiscard]] SqlResultCursor ExecuteWithSysnameParameters(SqlStatement& stmt,
                                                               std::string_view query,
                                                               std::vector<std::string_view> const& names)
    {
        constexpr std::size_t SysnameLength = 128;

        auto texts = std::vector<std::u16string> {};
        texts.reserve(names.size());
        for (auto const name: names)
            texts.emplace_back(Utf8ToUtf16(name));
        auto lengths = std::vector<SqlIndicator>(texts.size());

        stmt.Prepare(query);
        // The buffers die with this frame, on the throw path too; the parameters are sent by then.
        // Every driver provides these operations (the SqlDriver concept), so VisitDriver cannot throw. Each is called
        // unqualified, found by argument-dependent lookup on the driver's statement struct.
        auto const resetParameters = ::Lightweight::detail::Finally(
            [&stmt] { stmt.VisitDriver("catalog access", [](auto& handle) { (void) ResetParameters(handle); }); });
        for (auto const index: std::views::iota(std::size_t { 0 }, texts.size()))
        {
            lengths[index] = static_cast<SqlIndicator>(texts[index].size() * sizeof(char16_t));
            RequireStatementSuccess(stmt.VisitDriver("catalog access",
                                                     [&](auto& handle) {
                                                         return BindUtf16TextParameter(handle,
                                                                                       static_cast<std::uint16_t>(index + 1),
                                                                                       texts[index].data(),
                                                                                       SysnameLength,
                                                                                       lengths[index]);
                                                     }),
                                    stmt,
                                    "SQLBindParameter");
        }
        RequireStatementSuccess(
            stmt.VisitDriver("catalog access", [](auto& handle) { return Execute(handle); }), stmt, "SQLExecute");
        return SqlResultCursor(stmt);
    }

    /// Retrieves all non-primary key indexes for a table using ODBC SQLStatistics.
    ///
    /// @param stmt The SQL statement to use for reading.
    /// @param table The fully qualified table name.
    /// @param primaryKeys The list of primary key columns (used to filter out PK indexes).
    /// @return A vector of index definitions, excluding primary key indexes.
    /// MSSQL-specific path: SQLStatistics on the Microsoft ODBC driver returns no index
    /// rows for non-clustered, non-unique indexes in our environment, even with
    /// SQL_INDEX_ALL — leaving the schema reader thinking MSSQL has none. Query
    /// `sys.indexes` directly so the introspection lines up with what migrations created.
    [[nodiscard]] std::vector<IndexDefinition> AllIndexesMssql(SqlStatement& stmt,
                                                               FullyQualifiedTableName const& table,
                                                               std::vector<std::string> const& primaryKeys)
    {
        auto const schemaFilter = !table.schema.empty() ? "AND SCHEMA_NAME(t.schema_id) = ?"sv : ""sv;
        auto const sql = std::format(R"(SELECT i.name AS index_name,
                                    i.is_unique AS is_unique,
                                    c.name AS column_name,
                                    ic.key_ordinal AS key_ordinal
                             FROM sys.indexes i
                             INNER JOIN sys.tables t ON i.object_id = t.object_id
                             INNER JOIN sys.index_columns ic ON ic.object_id = i.object_id AND ic.index_id = i.index_id
                             INNER JOIN sys.columns c ON c.object_id = ic.object_id AND c.column_id = ic.column_id
                             WHERE t.name = ? {}
                               AND i.is_primary_key = 0
                               AND i.is_unique_constraint = 0
                               AND i.type > 0
                               AND ic.is_included_column = 0
                             ORDER BY i.name, ic.key_ordinal)",
                                     schemaFilter);

        auto names = std::vector<std::string_view> { table.table };
        if (!table.schema.empty())
            names.emplace_back(table.schema);
        auto indexStmt = SqlStatement { stmt.Connection() };
        auto cursor = ExecuteWithSysnameParameters(indexStmt, sql, names);
        struct Info
        {
            bool isUnique = false;
            std::vector<std::pair<int, std::string>> columns;
        };
        auto byName = std::map<std::string, Info> {};
        auto order = std::vector<std::string> {};
        while (cursor.FetchRow())
        {
            auto name = GetTextColumn(cursor, 1);
            auto isUnique = cursor.GetColumn<bool>(2);
            auto column = GetTextColumn(cursor, 3);
            auto ordinal = cursor.GetColumn<int>(4);
            if (!byName.contains(name))
                order.push_back(name);
            auto& info = byName[name];
            info.isUnique = isUnique;
            info.columns.emplace_back(ordinal, std::move(column));
        }

        auto result = std::vector<IndexDefinition> {};
        result.reserve(order.size());
        for (auto const& name: order)
        {
            auto info = std::move(byName.at(name));
            std::ranges::sort(info.columns, [](auto const& a, auto const& b) { return a.first < b.first; });
            auto cols = std::vector<std::string> {};
            cols.reserve(info.columns.size());
            for (auto& [_, col]: info.columns)
                cols.push_back(std::move(col));

            // Skip indexes whose columns exactly match the table's primary key — those are
            // implicit PK indexes that the cross-engine reader treats separately.
            bool const matchesPk =
                cols.size() == primaryKeys.size() && std::ranges::equal(cols, primaryKeys, [](auto const& a, auto const& b) {
                    return std::ranges::equal(a, b, [](char c1, char c2) {
                        return std::tolower(static_cast<unsigned char>(c1)) == std::tolower(static_cast<unsigned char>(c2));
                    });
                });
            if (matchesPk)
                continue;

            result.push_back(IndexDefinition {
                .name = name,
                .columns = std::move(cols),
                .isUnique = info.isUnique,
            });
        }
        return result;
    }

    std::vector<IndexDefinition> AllIndexes(SqlStatement& stmt,
                                            FullyQualifiedTableName const& table,
                                            std::vector<std::string> const& primaryKeys)
    {
        if (stmt.Connection().ServerType() == SqlServerType::MICROSOFT_SQL)
            return AllIndexesMssql(stmt, table, primaryKeys);

        try
        {
            // Use a separate statement to avoid issues with pending cursors from previous operations
            auto indexStmt = SqlStatement { stmt.Connection() };

            // Use SQL_INDEX_ALL to retrieve all index types
            auto const* catalog = SqlCatalogOf(indexStmt);
            auto const sqlResult =
                catalog
                    ? OpenSqlCatalog(indexStmt, catalog->statistics, { table.table, CatalogSchema(*catalog, table.schema) })
                    : Driver::OpenCatalog(indexStmt.DriverHandle(),
                                          { .kind = Driver::SqlCatalogRequest::Kind::Statistics,
                                            .catalog = table.catalog,
                                            .schema = table.schema,
                                            .table = table.table,
                                            .foreignCatalog = {},
                                            .foreignSchema = {},
                                            .foreignTable = {},
                                            .uniqueOnly = false,
                                            .wideText = indexStmt.Connection().AcceptsWideQueryText() });

            if (!Succeeded(sqlResult))
                return {};

            // ODBC SQLStatistics should return at least 13 columns per the spec.
            // However, some drivers (e.g., MS SQL ODBC Driver 18 in certain environments) may
            // return fewer columns. We need at least 9 columns (COLUMN_NAME) to process indexes.
            auto indexCursor = SqlResultCursor(indexStmt);
            constexpr size_t MinRequiredColumns = 9;
            auto const numColumns = indexCursor.NumColumnsAffected();
            if (numColumns < MinRequiredColumns)
                return {}; // Driver didn't return expected columns, return empty result

            // Map: index_name -> (columns sorted by ordinal_position, isUnique)
            struct IndexInfo
            {
                std::vector<std::pair<int16_t, std::string>> columnsWithOrdinal; // (ordinal, column_name)
                bool isUnique = false;
            };
            std::map<std::string, IndexInfo> indexMap;

            while (indexCursor.FetchRow())
            {
                // Column mappings from SQLStatistics result set:
                //   4: NON_UNIQUE (0 = unique, 1 = not unique, NULL for statistics rows)
                //   6: INDEX_NAME
                //   7: TYPE (SQL_TABLE_STAT=0, SQL_INDEX_CLUSTERED=1, SQL_INDEX_HASHED=2, SQL_INDEX_OTHER=3)
                //   8: ORDINAL_POSITION (column position in index)
                //   9: COLUMN_NAME

                // Skip statistics rows (TYPE == 0)
                auto typeOpt = indexCursor.GetNullableColumn<int16_t>(7);
                if (!typeOpt || *typeOpt == 0)
                    continue;

                auto indexNameOpt = GetNullableTextColumn(indexCursor, 6);
                auto columnNameOpt = GetNullableTextColumn(indexCursor, 9);

                if (!indexNameOpt || indexNameOpt->empty() || !columnNameOpt || columnNameOpt->empty())
                    continue;

                auto ordinalOpt = indexCursor.GetNullableColumn<int16_t>(8);
                auto nonUniqueOpt = indexCursor.GetNullableColumn<int16_t>(4);

                IndexInfo& info = indexMap[*indexNameOpt];
                info.columnsWithOrdinal.emplace_back(ordinalOpt.value_or(1), *columnNameOpt);
                // NON_UNIQUE: 0 means unique, 1 means not unique
                info.isUnique = (nonUniqueOpt.value_or(1) == 0);
            }

            // Convert map to vector, sorting columns by ordinal position
            std::vector<IndexDefinition> result;
            result.reserve(indexMap.size());

            for (auto& [indexName, info]: indexMap)
            {
                // Sort columns by ordinal position
                std::ranges::sort(info.columnsWithOrdinal, [](auto const& a, auto const& b) { return a.first < b.first; });

                // Extract column names
                std::vector<std::string> columns;
                columns.reserve(info.columnsWithOrdinal.size());
                for (auto const& [ordinal, col]: info.columnsWithOrdinal)
                    columns.push_back(col);

                // Filter out primary key indexes by comparing columns
                // An index matches the PK if it has the same columns in the same order
                bool isPrimaryKeyIndex = (columns.size() == primaryKeys.size())
                                         && std::ranges::equal(columns, primaryKeys, [](auto const& a, auto const& b) {
                                                // Case-insensitive comparison for some databases
                                                return std::ranges::equal(a, b, [](char c1, char c2) {
                                                    return std::tolower(static_cast<unsigned char>(c1))
                                                           == std::tolower(static_cast<unsigned char>(c2));
                                                });
                                            });

                if (isPrimaryKeyIndex)
                    continue;

                result.push_back(IndexDefinition {
                    .name = indexName,
                    .columns = std::move(columns),
                    .isUnique = info.isUnique,
                });
            }

            return result;
        }
        catch (std::exception const&)
        {
            // Index retrieval is optional - if it fails, return empty list
            return {};
        }
    }

    std::vector<std::string> AllIdentityColumns(SqlStatement& stmt, FullyQualifiedTableName const& table)
    {
        if (stmt.Connection().ServerType() == SqlServerType::MICROSOFT_SQL)
        {
            auto const schemaPart = !table.schema.empty() ? "AND s.name = ?"sv : ""sv;
            auto const sql = std::format(R"(SELECT c.name
                                            FROM sys.identity_columns c
                                            INNER JOIN sys.tables t ON c.object_id = t.object_id
                                            INNER JOIN sys.schemas s ON t.schema_id = s.schema_id
                                            WHERE t.name = ? {}
                                         )",
                                         schemaPart);

            try
            {
                auto names = std::vector<std::string_view> { table.table };
                if (!table.schema.empty())
                    names.emplace_back(table.schema);
                auto identityStmt = SqlStatement { stmt.Connection() };
                auto identityCursor = ExecuteWithSysnameParameters(identityStmt, sql, names);
                std::vector<std::string> identityCols;
                while (identityCursor.FetchRow())
                {
                    identityCols.push_back(GetTextColumn(identityCursor, 1));
                }
                return identityCols;
            }
            catch (std::exception const& error)
            {
                SqlLogger::GetLogger().OnWarning(std::format(
                    "Reading the identity columns of {} failed; none are reported: {}", table.table, error.what()));
                return {};
            }
        }
        return {};
    }

    // ============================================================================================
    // Batched MSSQL schema introspection
    //
    // The legacy per-table path issues ~5 ODBC catalog round-trips per table. For databases with
    // hundreds of tables this dominates the schema-read time. The batched path below answers the
    // entire schema with a handful of whole-database sys.* queries and then drives the SAME
    // EventHandler virtuals in the SAME order as the legacy loop, so downstream Table construction
    // is identical by construction.
    // ============================================================================================

    /// SQL-escapes a literal by doubling single quotes (for safe inlining into a sys.* query).
    [[nodiscard]] std::string EscapeSqlLiteral(std::string_view value)
    {
        auto result = std::string {};
        result.reserve(value.size());
        for (auto const ch: value)
        {
            if (ch == '\'')
                result.push_back('\'');
            result.push_back(ch);
        }
        return result;
    }

    /// One column as read from sys.columns + sys.types (+ default constraint).
    struct MssqlColumnRow
    {
        std::string name;
        /// Name of the underlying *system* type. For a column declared with an alias type
        /// (`CREATE TYPE ... FROM nvarchar(50)`) or with `sysname`, this is the base type
        /// (`nvarchar`), not the alias name — the alias name carries no type information and
        /// would otherwise fall into the unmapped-type fallback.
        std::string sysTypeName;
        int maxLength = 0;
        int precision = 0;
        int scale = 0;
        bool isNullable = true;
        bool isIdentity = false;
        std::string defaultValue;
    };

    /// All batched schema data, keyed by sys.objects.object_id.
    struct MssqlSchemaData
    {
        std::map<int64_t, std::vector<MssqlColumnRow>> columnsByObject;
        std::map<int64_t, std::vector<std::string>> primaryKeysByObject;
        std::map<int64_t, std::vector<ForeignKeyConstraint>> foreignKeysFromByObject;
        std::map<int64_t, std::vector<ForeignKeyConstraint>> externalForeignKeysByObject;
        std::map<int64_t, std::vector<IndexDefinition>> indexesByObject;
        std::map<int64_t, std::set<std::string>> uniqueColumnsByObject;
        // (schema, table) -> object_id, to align the AllTables enumeration order with the maps.
        std::map<std::pair<std::string, std::string>, int64_t> objectIdByName;
    };

    /// Reads (schema, name) -> object_id for all user tables, scoped to @p schema if non-empty.
    void LoadMssqlTableObjectIds(SqlStatement& stmt, std::string_view schema, MssqlSchemaData& data)
    {
        auto const schemaFilter =
            !schema.empty() ? std::format("WHERE s.name = '{}'", EscapeSqlLiteral(schema)) : std::string {};
        auto const sql = std::format(R"(SELECT t.object_id, s.name, t.name
                                        FROM sys.tables t
                                        INNER JOIN sys.schemas s ON t.schema_id = s.schema_id
                                        {})",
                                     schemaFilter);
        auto cursor = stmt.ExecuteDirect(sql);
        while (cursor.FetchRow())
        {
            auto const objectId = static_cast<int64_t>(cursor.GetColumn<int>(1));
            auto schemaName = GetNullableTextColumn(cursor, 2).value_or("");
            auto tableName = GetNullableTextColumn(cursor, 3).value_or("");
            data.objectIdByName[{ std::move(schemaName), std::move(tableName) }] = objectId;
        }
    }

    /// Query 1: columns + types + identity + default constraints, ordered by (object_id, column_id).
    void LoadMssqlColumns(SqlStatement& stmt, std::string_view schema, MssqlSchemaData& data)
    {
        auto const schemaFilter = !schema.empty()
                                      ? std::format("WHERE SCHEMA_NAME(t.schema_id) = '{}'", EscapeSqlLiteral(schema))
                                      : std::string {};
        // COALESCE(baseType.name, userType.name): alias types (`CREATE TYPE ... FROM nvarchar(50)`,
        // and the built-in `sysname`) have a user_type_id of their own but carry the type
        // information of their base system type. Resolving them here keeps a column declared with
        // an alias type mapped exactly like the same column declared with its base type — the
        // legacy SQLColumns path sees the resolved ODBC type as well. The LEFT JOIN keeps
        // exotic/CLR types (whose system_type_id has no sys.types row of its own) in the result,
        // falling back to their own name.
        auto const sql = std::format(R"(SELECT c.object_id,
                                               c.column_id,
                                               c.name,
                                               COALESCE(bt.name, ty.name),
                                               CAST(c.max_length AS int),
                                               CAST(c.precision AS int),
                                               CAST(c.scale AS int),
                                               CAST(c.is_nullable AS int),
                                               CAST(c.is_identity AS int),
                                               dc.definition
                                        FROM sys.columns c
                                        INNER JOIN sys.tables t ON c.object_id = t.object_id
                                        INNER JOIN sys.types ty ON c.user_type_id = ty.user_type_id
                                        LEFT JOIN sys.types bt ON ty.system_type_id = bt.user_type_id
                                        LEFT JOIN sys.default_constraints dc
                                               ON dc.parent_object_id = c.object_id
                                              AND dc.parent_column_id = c.column_id
                                        {}
                                        ORDER BY c.object_id, c.column_id)",
                                     schemaFilter);
        auto cursor = stmt.ExecuteDirect(sql);
        while (cursor.FetchRow())
        {
            auto const objectId = static_cast<int64_t>(cursor.GetColumn<int>(1));
            auto row = MssqlColumnRow {
                .name = GetNullableTextColumn(cursor, 3).value_or(""),
                .sysTypeName = GetNullableTextColumn(cursor, 4).value_or(""),
                .maxLength = cursor.GetNullableColumn<int>(5).value_or(0),
                .precision = cursor.GetNullableColumn<int>(6).value_or(0),
                .scale = cursor.GetNullableColumn<int>(7).value_or(0),
                .isNullable = cursor.GetNullableColumn<int>(8).value_or(1) != 0,
                .isIdentity = cursor.GetNullableColumn<int>(9).value_or(0) != 0,
                .defaultValue = GetNullableTextColumn(cursor, 10).value_or(""),
            };
            data.columnsByObject[objectId].push_back(std::move(row));
        }
    }

    /// Query 2: primary-key columns, ordered by (object_id, key_ordinal).
    void LoadMssqlPrimaryKeys(SqlStatement& stmt, std::string_view schema, MssqlSchemaData& data)
    {
        auto const schemaFilter =
            !schema.empty() ? std::format("AND SCHEMA_NAME(t.schema_id) = '{}'", EscapeSqlLiteral(schema)) : std::string {};
        auto const sql = std::format(R"(SELECT i.object_id, c.name, ic.key_ordinal
                                        FROM sys.indexes i
                                        INNER JOIN sys.tables t ON i.object_id = t.object_id
                                        INNER JOIN sys.index_columns ic
                                               ON ic.object_id = i.object_id AND ic.index_id = i.index_id
                                        INNER JOIN sys.columns c
                                               ON c.object_id = ic.object_id AND c.column_id = ic.column_id
                                        WHERE i.is_primary_key = 1 {}
                                        ORDER BY i.object_id, ic.key_ordinal)",
                                     schemaFilter);
        auto cursor = stmt.ExecuteDirect(sql);
        while (cursor.FetchRow())
        {
            auto const objectId = static_cast<int64_t>(cursor.GetColumn<int>(1));
            auto name = GetNullableTextColumn(cursor, 2).value_or("");
            if (!name.empty())
                data.primaryKeysByObject[objectId].push_back(std::move(name));
        }
    }

    /// Query 3: foreign keys. Each constraint yields an OnForeignKey entry for the parent (child)
    /// table and an OnExternalForeignKey entry for the referenced (primary) table.
    void LoadMssqlForeignKeys(SqlStatement& stmt, std::string_view database, std::string_view schema, MssqlSchemaData& data)
    {
        auto const schemaFilter = !schema.empty()
                                      ? std::format("WHERE SCHEMA_NAME(pt.schema_id) = '{}'", EscapeSqlLiteral(schema))
                                      : std::string {};
        // One row per (constraint, column position). Composite keys span multiple rows; group by
        // fk.object_id and order by constraint_column_id to reconstruct column order.
        auto const sql = std::format(R"(SELECT fk.object_id,
                                               pt.object_id,
                                               SCHEMA_NAME(pt.schema_id),
                                               pt.name,
                                               pc.name,
                                               rt.object_id,
                                               SCHEMA_NAME(rt.schema_id),
                                               rt.name,
                                               rc.name,
                                               fkc.constraint_column_id
                                        FROM sys.foreign_keys fk
                                        INNER JOIN sys.foreign_key_columns fkc ON fkc.constraint_object_id = fk.object_id
                                        INNER JOIN sys.tables pt ON fk.parent_object_id = pt.object_id
                                        INNER JOIN sys.tables rt ON fk.referenced_object_id = rt.object_id
                                        INNER JOIN sys.columns pc
                                               ON pc.object_id = fkc.parent_object_id
                                              AND pc.column_id = fkc.parent_column_id
                                        INNER JOIN sys.columns rc
                                               ON rc.object_id = fkc.referenced_object_id
                                              AND rc.column_id = fkc.referenced_column_id
                                        {}
                                        ORDER BY fk.object_id, fkc.constraint_column_id)",
                                     schemaFilter);
        auto cursor = stmt.ExecuteDirect(sql);

        struct FkAccumulator
        {
            int64_t parentObjectId = 0;
            int64_t referencedObjectId = 0;
            FullyQualifiedTableName parentTable;
            FullyQualifiedTableName referencedTable;
            std::vector<std::string> parentColumns;
            std::vector<std::string> referencedColumns;
        };
        // Keyed by the FK constraint's own object_id (unique per constraint). Insertion order is
        // tracked so emission follows fk.object_id / constraint_column_id order, matching the
        // legacy driver-reported ordering as closely as the catalog allows.
        auto byConstraint = std::map<int64_t, FkAccumulator> {};
        auto constraintOrder = std::vector<int64_t> {};
        while (cursor.FetchRow())
        {
            // Read EVERY column once, in strict ascending order. The MS SQL Server ODBC driver
            // retrieves unbound columns via SQLGetData, which forbids reading a lower column index
            // after a higher one — reading col 5 (parent column) after cols 6-8 (referenced table)
            // raised 07009 "Invalid Descriptor Index". Pull all fields into locals first, then group.
            auto const fkObjectId = static_cast<int64_t>(cursor.GetColumn<int>(1));
            auto const parentObjectId = static_cast<int64_t>(cursor.GetNullableColumn<int>(2).value_or(0));
            auto parentSchema = GetNullableTextColumn(cursor, 3).value_or("");
            auto parentTableName = GetNullableTextColumn(cursor, 4).value_or("");
            auto parentColumn = GetNullableTextColumn(cursor, 5).value_or("");
            auto const referencedObjectId = static_cast<int64_t>(cursor.GetNullableColumn<int>(6).value_or(0));
            auto referencedSchema = GetNullableTextColumn(cursor, 7).value_or("");
            auto referencedTableName = GetNullableTextColumn(cursor, 8).value_or("");
            auto referencedColumn = GetNullableTextColumn(cursor, 9).value_or("");

            if (!byConstraint.contains(fkObjectId))
            {
                constraintOrder.push_back(fkObjectId);
                auto& acc = byConstraint[fkObjectId];
                acc.parentObjectId = parentObjectId;
                acc.parentTable = FullyQualifiedTableName {
                    .catalog = std::string(database),
                    .schema = std::move(parentSchema),
                    .table = std::move(parentTableName),
                };
                acc.referencedObjectId = referencedObjectId;
                acc.referencedTable = FullyQualifiedTableName {
                    .catalog = std::string(database),
                    .schema = std::move(referencedSchema),
                    .table = std::move(referencedTableName),
                };
            }
            auto& acc = byConstraint[fkObjectId];
            acc.parentColumns.push_back(std::move(parentColumn));
            acc.referencedColumns.push_back(std::move(referencedColumn));
        }

        for (auto const fkObjectId: constraintOrder)
        {
            auto const& acc = byConstraint.at(fkObjectId);
            auto constraint = ForeignKeyConstraint {
                .foreignKey = { .table = acc.parentTable, .columns = acc.parentColumns },
                .primaryKey = { .table = acc.referencedTable, .columns = acc.referencedColumns },
            };
            // OnForeignKey is emitted on the parent (child) table; OnExternalForeignKey on the
            // referenced (primary) table.
            data.foreignKeysFromByObject[acc.parentObjectId].push_back(constraint);
            data.externalForeignKeysByObject[acc.referencedObjectId].push_back(std::move(constraint));
        }

        // NOTE: foreign-key array order is canonicalized downstream (see CanonicalizeForeignKeys,
        // applied in OnTableEnd of both the production and comparison event handlers), so we do NOT
        // try to reproduce SQLForeignKeys' collation-dependent row order here. FK creation is
        // order-independent on restore; a single canonical order makes backup output deterministic
        // regardless of driver/collation and avoids matching SQL Server's collation in C++.
    }

    /// Query 4: non-PK indexes. Mirrors AllIndexesMssql but whole-DB: the per-table `WHERE t.name`
    /// filter is removed and t.object_id added so rows can be grouped by (object_id, index_name).
    void LoadMssqlIndexes(SqlStatement& stmt, std::string_view schema, MssqlSchemaData& data)
    {
        auto const schemaFilter =
            !schema.empty() ? std::format("AND SCHEMA_NAME(t.schema_id) = '{}'", EscapeSqlLiteral(schema)) : std::string {};
        auto const sql = std::format(R"(SELECT t.object_id,
                                               i.name AS index_name,
                                               CAST(i.is_unique AS int) AS is_unique,
                                               c.name AS column_name,
                                               CAST(ic.key_ordinal AS int) AS key_ordinal
                                        FROM sys.indexes i
                                        INNER JOIN sys.tables t ON i.object_id = t.object_id
                                        INNER JOIN sys.index_columns ic
                                               ON ic.object_id = i.object_id AND ic.index_id = i.index_id
                                        INNER JOIN sys.columns c
                                               ON c.object_id = ic.object_id AND c.column_id = ic.column_id
                                        WHERE i.is_primary_key = 0
                                          AND i.is_unique_constraint = 0
                                          AND i.type > 0
                                          AND ic.is_included_column = 0
                                          {}
                                        ORDER BY t.object_id, i.name, ic.key_ordinal)",
                                     schemaFilter);
        auto cursor = stmt.ExecuteDirect(sql);

        struct IndexInfo
        {
            bool isUnique = false;
            std::vector<std::pair<int, std::string>> columns; // (key_ordinal, column_name)
        };
        // Index names are NOT unique across tables, so key by (object_id, index_name).
        auto byKey = std::map<std::pair<int64_t, std::string>, IndexInfo> {};
        auto order = std::vector<std::pair<int64_t, std::string>> {};
        while (cursor.FetchRow())
        {
            auto const objectId = static_cast<int64_t>(cursor.GetColumn<int>(1));
            auto name = GetNullableTextColumn(cursor, 2).value_or("");
            auto const isUnique = cursor.GetNullableColumn<int>(3).value_or(0) != 0;
            auto column = GetNullableTextColumn(cursor, 4).value_or("");
            auto const ordinal = cursor.GetNullableColumn<int>(5).value_or(0);
            auto const key = std::pair<int64_t, std::string> { objectId, name };
            if (!byKey.contains(key))
                order.push_back(key);
            auto& info = byKey[key];
            info.isUnique = isUnique;
            info.columns.emplace_back(ordinal, std::move(column));
        }

        for (auto const& key: order)
        {
            auto info = std::move(byKey.at(key));
            std::ranges::sort(info.columns, [](auto const& a, auto const& b) { return a.first < b.first; });
            auto cols = std::vector<std::string> {};
            cols.reserve(info.columns.size());
            for (auto& [_, col]: info.columns)
                cols.push_back(std::move(col));

            // Skip indexes whose column set exactly matches the table's primary key (case-insensitive,
            // same count) — those are implicit PK indexes the cross-engine reader treats separately.
            auto const pkIt = data.primaryKeysByObject.find(key.first);
            auto const& primaryKeys = pkIt != data.primaryKeysByObject.end() ? pkIt->second : std::vector<std::string> {};
            bool const matchesPk =
                cols.size() == primaryKeys.size() && std::ranges::equal(cols, primaryKeys, [](auto const& a, auto const& b) {
                    return std::ranges::equal(a, b, [](char c1, char c2) {
                        return std::tolower(static_cast<unsigned char>(c1)) == std::tolower(static_cast<unsigned char>(c2));
                    });
                });
            if (matchesPk)
                continue;

            data.indexesByObject[key.first].push_back(IndexDefinition {
                .name = key.second,
                .columns = std::move(cols),
                .isUnique = info.isUnique,
            });
        }
    }

    /// Query 5: single-column unique indexes -> per-column isUnique membership. Matches the legacy
    /// AllUniqueColumns rule (only single-column unique indexes contribute).
    void LoadMssqlUniqueColumns(SqlStatement& stmt, std::string_view schema, MssqlSchemaData& data)
    {
        auto const schemaFilter =
            !schema.empty() ? std::format("AND SCHEMA_NAME(t.schema_id) = '{}'", EscapeSqlLiteral(schema)) : std::string {};
        auto const sql = std::format(R"(SELECT t.object_id, i.index_id, c.name
                                        FROM sys.indexes i
                                        INNER JOIN sys.tables t ON i.object_id = t.object_id
                                        INNER JOIN sys.index_columns ic
                                               ON ic.object_id = i.object_id AND ic.index_id = i.index_id
                                        INNER JOIN sys.columns c
                                               ON c.object_id = ic.object_id AND c.column_id = ic.column_id
                                        WHERE i.is_unique = 1 {}
                                        ORDER BY t.object_id, i.index_id)",
                                     schemaFilter);
        auto cursor = stmt.ExecuteDirect(sql);

        // Collect columns per (object_id, index_id); keep only single-column unique indexes.
        struct UniqueIndexAccumulator
        {
            int64_t objectId = 0;
            std::vector<std::string> columns;
        };
        auto byIndex = std::map<std::pair<int64_t, int>, UniqueIndexAccumulator> {};
        while (cursor.FetchRow())
        {
            auto const objectId = static_cast<int64_t>(cursor.GetColumn<int>(1));
            auto const indexId = cursor.GetNullableColumn<int>(2).value_or(0);
            auto column = GetNullableTextColumn(cursor, 3).value_or("");
            auto& acc = byIndex[{ objectId, indexId }];
            acc.objectId = objectId;
            if (!column.empty())
                acc.columns.push_back(std::move(column));
        }
        for (auto const& [_, acc]: byIndex)
        {
            if (acc.columns.size() == 1)
                data.uniqueColumnsByObject[acc.objectId].insert(acc.columns.front());
        }
    }

    /// The keys of one table that mark its columns: what `detail::ReadOneTableLegacy` computes before it reads them.
    struct KeyContext
    {
        /// The primary-key columns.
        std::span<std::string const> primaryKeys;
        /// The columns that are unique on their own.
        std::span<std::string const> uniqueColumns;
        /// The identity (auto-increment) columns.
        std::span<std::string const> identityColumns;
        /// The table's outgoing foreign keys.
        std::span<ForeignKeyConstraint const> foreignKeys;
    };

    /// Parses the "(p[, s])" of a DECIMAL or NUMERIC column's dialect type string.
    /// @param typeString The dialect type string, which contains '('.
    /// @return The Decimal it declares; 0 for a part that is missing or not a number.
    SqlColumnTypeDefinitions::Decimal ParseDecimalTypeString(std::string const& typeString)
    {
        auto precision = std::size_t {};
        auto scale = std::size_t {};
        auto const open = typeString.find('(');
        auto const close = typeString.find(')', open);
        if (close != std::string::npos)
        {
            auto const inner = std::string_view { typeString }.substr(open + 1, close - open - 1);
            auto parseSize = [](std::string_view sv) -> std::size_t {
                while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
                    sv.remove_prefix(1);
                while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
                    sv.remove_suffix(1);
                auto value = std::size_t {};
                auto const result = std::from_chars(sv.data(), sv.data() + sv.size(), value);
                return result.ec == std::errc {} ? value : 0;
            };
            auto const comma = inner.find(',');
            if (comma != std::string_view::npos)
            {
                precision = parseSize(inner.substr(0, comma));
                scale = parseSize(inner.substr(comma + 1));
            }
            else
            {
                precision = parseSize(inner);
            }
        }
        return SqlColumnTypeDefinitions::Decimal { .precision = precision, .scale = scale };
    }

    /// Corrects @p column's type by its dialect type string where the reported type misses what the name says: the
    /// floating-point widths, GUID, PostgreSQL's bool, and a SQLite DECIMAL/NUMERIC with "(p, s)".
    /// @param column The column to correct in place.
    void ApplyTypeNameFixups(Column& column)
    {
        try
        {
            // some special handling of weird types
            // NB: `money` needs no fixup: the driver reports its true COLUMN_SIZE /
            // DECIMAL_DIGITS (19 / 4 on MS SQL Server), which is exactly what
            // MakeColumnTypeFromNative turns into Decimal { 19, 4 }. Overwriting
            // the precision here would report a wrong precision and scale to every
            // consumer of SqlSchema::Column.
            if (auto const floatType = LookupFloatColumnType(column.dialectDependantTypeString))
            {
                column.type = *floatType;
            }
            else if (std::ranges::contains(GuidTypeNames, std::string_view { column.dialectDependantTypeString }))
            {
                column.type = SqlColumnTypeDefinitions::Guid {};
            }
            // PostgreSQL ODBC driver reports BOOLEAN as VARCHAR - handle it specially
            else if (column.dialectDependantTypeString == "bool")
            {
                column.type = SqlColumnTypeDefinitions::Bool {};
            }
            // SQLite is dynamically typed; the ODBC driver reports columns declared as
            // `DECIMAL(p, s)` as SQL_VARCHAR (so they map to a character type).
            // Recover the canonical Decimal by parsing the dialect type string
            // when it carries `(p, s)`. Drivers that reported the column as SQL_DECIMAL/
            // SQL_NUMERIC already produced a Decimal — leave those untouched, and don't
            // collapse a parenless `numeric` to `Decimal(0,0)`.
            else if ((column.dialectDependantTypeString.starts_with("DECIMAL")
                      || column.dialectDependantTypeString.starts_with("decimal")
                      || column.dialectDependantTypeString.starts_with("NUMERIC")
                      || column.dialectDependantTypeString.starts_with("numeric"))
                     && column.dialectDependantTypeString.contains('('))
            {
                column.type = ParseDecimalTypeString(column.dialectDependantTypeString);
            }
        }
        catch (std::exception const& error)
        {
            // The column keeps the type the catalog reported: a fix-up is a refinement, never a reason to fail.
            SqlLogger::GetLogger().OnWarning(std::format("ignoring a column type fix-up that failed: {}", error.what()));
        }
    }

    /// Sets the properties of @p column that the table's keys give: primary key, unique, auto-increment, foreign key.
    /// @param column The column to mark in place.
    /// @param keys The table's keys.
    void ApplyKeyProperties(Column& column, KeyContext const& keys)
    {
        column.isPrimaryKey = std::ranges::contains(keys.primaryKeys, column.name);
        column.isUnique = std::ranges::contains(keys.uniqueColumns, column.name);
        column.isAutoIncrement = std::ranges::contains(keys.identityColumns, column.name);
        auto const referencesColumn = [&column](ForeignKeyConstraint const& fk) {
            return std::ranges::contains(fk.foreignKey.columns, column.name);
        };
        column.isForeignKey = std::ranges::any_of(keys.foreignKeys, referencesColumn);
        if (auto const p = std::ranges::find_if(keys.foreignKeys, referencesColumn); p != keys.foreignKeys.end())
            column.foreignKeyConstraint = *p;
    }

    /// Reads the columns of @p tableName with the SQL catalog @p catalog, reporting each through @p eventHandler: the
    /// counterpart of the @c SQLColumns loop of `detail::ReadOneTableLegacy` for a driver without catalog functions.
    /// @param stmt The statement whose connection reads the columns (on a statement of its own).
    /// @param catalog The SQL catalog of the connection's dialect.
    /// @param tableSchema The schema of the table; empty for the catalog's default.
    /// @param tableName The table to read.
    /// @param keys The table's keys, which mark its columns.
    /// @param eventHandler Receives each column.
    void ReadColumnsThroughSqlCatalog(SqlStatement& stmt,
                                      SqlCatalogQueries const& catalog,
                                      std::string_view tableSchema,
                                      std::string const& tableName,
                                      KeyContext const& keys,
                                      EventHandler& eventHandler)
    {
        auto columnStmt = SqlStatement { stmt.Connection() };
        RequireStatementSuccess(
            OpenSqlCatalog(columnStmt, catalog.columns, { tableName, CatalogSchema(catalog, tableSchema) }),
            columnStmt,
            "reading the catalog's columns");
        auto const& formatter = stmt.Connection().QueryFormatter();
        auto cursor = SqlResultCursor(columnStmt);
        while (cursor.FetchRow())
        {
            auto column = Column {};
            column.name = GetNullableTextColumn(cursor, 1).value_or("");
            auto const declaredType = GetNullableTextColumn(cursor, 2).value_or("");
            column.isNullable = cursor.GetNullableColumn<int>(3).value_or(0) == 0;
            column.defaultValue = GetNullableTextColumn(cursor, 4).value_or("");
            auto catalogType = formatter.CatalogColumnType(declaredType);
            if (!catalogType)
            {
                SqlLogger::GetLogger().OnError(SqlError::UNSUPPORTED_TYPE);
                throw std::runtime_error(std::format("Unsupported data type: {}", declaredType));
            }
            column.type = catalogType->type;
            column.size = catalogType->size;
            column.decimalDigits = catalogType->decimalDigits;
            column.dialectDependantTypeString = std::move(catalogType->typeName);
            ApplyTypeNameFixups(column);
            ApplyKeyProperties(column, keys);
            eventHandler.OnColumn(column);
        }
    }

} // namespace

namespace detail
{
    namespace
    {
        // LOB sentinel sizes: the MS SQL Server ODBC driver reports these COLUMN_SIZE values via
        // SQLColumns for max/LOB types, and the legacy reader stores them verbatim. To stay
        // byte-identical we reproduce the same magic sizes for text/varchar(max)/image and for
        // ntext/nvarchar(max). (sys.columns.max_length is just -1 for all of these, so the type
        // name plus the -1 sentinel is what selects the LOB form.)
        constexpr std::size_t LobSizeNonUnicode = 2147483647; // text, varchar(max), image, varbinary(max)
        constexpr std::size_t LobSizeUnicode = 1073741823;    // ntext, nvarchar(max)

        // sys.columns.max_length is in BYTES. max_length == -1 is the MAX/LOB sentinel, which the
        // legacy path represents as size == 0.
        std::size_t MssqlByteSize(int maxLength) noexcept
        {
            return maxLength < 0 ? 0 : static_cast<std::size_t>(maxLength);
        }
        // For the N-types (nchar/nvarchar/ntext) the logical character count is half the byte size.
        std::size_t MssqlCharSize(int maxLength) noexcept
        {
            return maxLength < 0 ? 0 : static_cast<std::size_t>(maxLength) / 2;
        }

        // Integral / boolean. Returns std::nullopt if sysTypeName is not in this category.
        std::optional<SqlColumnTypeDefinition> MssqlIntegralType(std::string_view sysTypeName)
        {
            using namespace SqlColumnTypeDefinitions;
            if (sysTypeName == "int")
                return Integer {};
            if (sysTypeName == "bigint")
                return Bigint {};
            if (sysTypeName == "smallint")
                return Smallint {};
            if (sysTypeName == "tinyint")
                return Tinyint {};
            if (sysTypeName == "bit")
                return Bool {};
            return std::nullopt;
        }

        // Exact / approximate numeric.
        std::optional<SqlColumnTypeDefinition> MssqlNumericType(std::string_view sysTypeName,
                                                                detail::MssqlColumnMetrics metrics)
        {
            using namespace SqlColumnTypeDefinitions;
            // decimal/numeric carry their (precision, scale) from sys.columns; money/smallmoney
            // are fixed-scale decimals where sys.columns reports precision 19/10 and scale 4.
            if (sysTypeName == "decimal" || sysTypeName == "numeric" || sysTypeName == "money"
                || sysTypeName == "smallmoney")
                return Decimal { .precision = static_cast<std::size_t>(metrics.precision < 0 ? 0 : metrics.precision),
                                 .scale = static_cast<std::size_t>(metrics.scale < 0 ? 0 : metrics.scale) };
            // float/real report their true width; sys.columns gives real a precision of 24.
            if (sysTypeName == "float" || sysTypeName == "real")
                return Real { .precision = MssqlFloatPrecision(static_cast<std::size_t>(std::max(metrics.precision, 0))) };
            return std::nullopt;
        }

        // Character (Unicode and non-Unicode).
        std::optional<SqlColumnTypeDefinition> MssqlCharacterType(std::string_view sysTypeName, int maxLength)
        {
            using namespace SqlColumnTypeDefinitions;
            bool const isMax = maxLength < 0;
            // Non-Unicode (size in bytes == characters).
            if (sysTypeName == "char")
                return Char { .size = MssqlByteSize(maxLength) };
            // varchar(max) (max_length == -1) is a LOB: the driver reports COLUMN_SIZE 2147483647.
            if (sysTypeName == "varchar")
                return Varchar { .size = isMax ? LobSizeNonUnicode : MssqlByteSize(maxLength) };
            // text is always a LOB, with the size varchar(max) reports. The flag is what keeps it text
            // through a backup and restore.
            if (sysTypeName == "text")
                return Varchar { .size = LobSizeNonUnicode, .legacyLob = true };
            // Unicode (size in characters == bytes / 2).
            if (sysTypeName == "nchar")
                return NChar { .size = MssqlCharSize(maxLength) };
            // nvarchar(max) is a LOB: the driver reports COLUMN_SIZE 1073741823.
            if (sysTypeName == "nvarchar")
                return NVarchar { .size = isMax ? LobSizeUnicode : MssqlCharSize(maxLength) };
            if (sysTypeName == "ntext")
                return NVarchar { .size = LobSizeUnicode, .legacyLob = true };
            return std::nullopt;
        }

        // Binary.
        std::optional<SqlColumnTypeDefinition> MssqlBinaryType(std::string_view sysTypeName, int maxLength)
        {
            using namespace SqlColumnTypeDefinitions;
            if (sysTypeName == "binary")
                return Binary { .size = MssqlByteSize(maxLength) };
            // varbinary(max) is a LOB: the driver reports COLUMN_SIZE 2147483647.
            if (sysTypeName == "varbinary")
                return VarBinary { .size = maxLength < 0 ? LobSizeNonUnicode : MssqlByteSize(maxLength) };
            if (sysTypeName == "image")
                return VarBinary { .size = LobSizeNonUnicode, .legacyLob = true };
            return std::nullopt;
        }

        // Identifiers / temporal.
        std::optional<SqlColumnTypeDefinition> MssqlIdentifierOrTemporalType(std::string_view sysTypeName, int maxLength)
        {
            using namespace SqlColumnTypeDefinitions;
            if (sysTypeName == "uniqueidentifier")
                return Guid {};
            if (sysTypeName == "date")
                return Date {};
            if (sysTypeName == "time")
                return Time {};
            if (sysTypeName == "datetime" || sysTypeName == "datetime2" || sysTypeName == "smalldatetime"
                || sysTypeName == "datetimeoffset")
                return DateTime {};
            // rowversion is the modern alias for timestamp; both are 8-byte binary stamps.
            if (sysTypeName == "timestamp" || sysTypeName == "rowversion")
                return VarBinary { .size = MssqlByteSize(maxLength) };
            return std::nullopt;
        }
    } // namespace

    std::size_t CatalogColumnSize(int reportedSize, std::string_view dialectTypeName)
    {
        if (reportedSize <= 0 || std::ranges::contains(UnsizedTypeNames, dialectTypeName))
            return 0;
        return static_cast<std::size_t>(reportedSize);
    }

    SqlColumnTypeDefinition MakeColumnTypeFromMssqlSysType(std::string_view sysTypeName, MssqlColumnMetrics metrics)
    {
        using namespace SqlColumnTypeDefinitions;

        if (auto type = MssqlIntegralType(sysTypeName))
            return *type;
        if (auto type = MssqlNumericType(sysTypeName, metrics))
            return *type;
        if (auto type = MssqlCharacterType(sysTypeName, metrics.maxLength))
            return *type;
        if (auto type = MssqlBinaryType(sysTypeName, metrics.maxLength))
            return *type;
        if (auto type = MssqlIdentifierOrTemporalType(sysTypeName, metrics.maxLength))
            return *type;

        // Unknown / unmapped: fall back to a sized Varchar so callers still get a usable type.
        return Varchar { .size = MssqlByteSize(metrics.maxLength) };
    }

    namespace
    {
        // Builds each Column for one table from its batched sys.columns rows and emits it through the
        // handler, applying the same primary-key / foreign-key / unique flags the legacy per-table
        // path sets. Extracted from ReadAllTablesBatchedMssql to keep that loop's complexity bounded.
        void EmitMssqlColumns(std::vector<MssqlColumnRow> const& columnRows,
                              std::vector<std::string> const& primaryKeys,
                              std::vector<ForeignKeyConstraint> const& foreignKeys,
                              std::set<std::string> const& uniqueColumns,
                              EventHandler& eventHandler)
        {
            auto const matchesColumn = [](Column const& column) {
                return [&column](ForeignKeyConstraint const& fk) {
                    return std::ranges::contains(fk.foreignKey.columns, column.name);
                };
            };

            for (auto const& columnRow: columnRows)
            {
                auto column = Column {};
                column.name = columnRow.name;
                column.dialectDependantTypeString = columnRow.sysTypeName;
                column.type = MakeColumnTypeFromMssqlSysType(
                    columnRow.sysTypeName,
                    { .maxLength = columnRow.maxLength, .precision = columnRow.precision, .scale = columnRow.scale });
                column.isNullable = columnRow.isNullable;
                column.defaultValue = columnRow.defaultValue;
                column.isPrimaryKey = std::ranges::contains(primaryKeys, column.name);
                column.isUnique = uniqueColumns.contains(column.name);
                column.isAutoIncrement = columnRow.isIdentity;
                column.isForeignKey = std::ranges::any_of(foreignKeys, matchesColumn(column));
                if (auto const p = std::ranges::find_if(foreignKeys, matchesColumn(column)); p != foreignKeys.end())
                    column.foreignKeyConstraint = *p;
                eventHandler.OnColumn(column);
            }
        }

        // Emits one table's primary keys, foreign keys, indexes, and columns through the handler,
        // looking each set up by object id in the pre-loaded MssqlSchemaData. Extracted from
        // ReadAllTablesBatchedMssql so that loop stays under the cognitive-complexity threshold.
        // Returns false if the handler vetoed the table via OnTable (caller skips it).
        bool EmitMssqlTable(MssqlSchemaData const& data,
                            TableWithSchema const& tableEntry,
                            std::string_view schema,
                            EventHandler& eventHandler)
        {
            auto const& tableName = tableEntry.name;
            auto const tableSchema = tableEntry.schema.empty() ? std::string(schema) : tableEntry.schema;

            // Harmless on MSSQL, kept to mirror the legacy loop exactly.
            if (tableName == "sqlite_sequence")
                return false;
            if (!eventHandler.OnTable(tableSchema, tableName))
                return false;

            auto const objectIdIt = data.objectIdByName.find({ tableSchema, tableName });
            auto const objectId = objectIdIt != data.objectIdByName.end() ? objectIdIt->second : int64_t { 0 };

            // Looks up @p byObject[objectId], returning a reference to a shared empty fallback when the
            // table has no entry (so callers always get a valid const reference).
            auto const lookupOr = [objectId](auto const& byObject, auto const& fallback) -> auto const& {
                auto const it = byObject.find(objectId);
                return it != byObject.end() ? it->second : fallback;
            };
            static auto const emptyKeys = std::vector<std::string> {};
            static auto const emptyForeignKeys = std::vector<ForeignKeyConstraint> {};
            static auto const emptyIndexes = std::vector<IndexDefinition> {};
            static auto const emptyUnique = std::set<std::string> {};

            auto const& primaryKeys = lookupOr(data.primaryKeysByObject, emptyKeys);
            eventHandler.OnPrimaryKeys(tableName, primaryKeys);

            auto const& foreignKeys = lookupOr(data.foreignKeysFromByObject, emptyForeignKeys);
            for (auto const& foreignKey: foreignKeys)
                eventHandler.OnForeignKey(foreignKey);
            for (auto const& foreignKey: lookupOr(data.externalForeignKeysByObject, emptyForeignKeys))
                eventHandler.OnExternalForeignKey(foreignKey);

            eventHandler.OnIndexes(lookupOr(data.indexesByObject, emptyIndexes));

            auto const& uniqueColumns = lookupOr(data.uniqueColumnsByObject, emptyUnique);
            auto const columnsIt = data.columnsByObject.find(objectId);
            if (columnsIt != data.columnsByObject.end())
                EmitMssqlColumns(columnsIt->second, primaryKeys, foreignKeys, uniqueColumns, eventHandler);

            eventHandler.OnTableEnd();
            return true;
        }
    } // namespace

    void ReadAllTablesBatchedMssql(SqlStatement& stmt,
                                   std::string_view database,
                                   std::string_view schema,
                                   EventHandler& eventHandler)
    {
        ZoneScopedN("SqlSchema::ReadAllTablesBatchedMssql");
        if (!schema.empty())
            ZoneTextObject(schema);

        // Enumerate tables in exactly the same order as the legacy path (SQLTables).
        auto const tablesWithSchema = AllTables(stmt, database, schema);

        auto tableNames = std::vector<std::string> {};
        tableNames.reserve(tablesWithSchema.size());
        for (auto const& t: tablesWithSchema)
            tableNames.emplace_back(t.name);
        eventHandler.OnTables(tableNames);

        // Run the whole-database catalog queries once.
        auto data = MssqlSchemaData {};
        LoadMssqlTableObjectIds(stmt, schema, data);
        LoadMssqlColumns(stmt, schema, data);
        LoadMssqlPrimaryKeys(stmt, schema, data);
        LoadMssqlForeignKeys(stmt, database, schema, data);
        LoadMssqlIndexes(stmt, schema, data);
        LoadMssqlUniqueColumns(stmt, schema, data);

        for (auto const& tableEntry: tablesWithSchema)
            EmitMssqlTable(data, tableEntry, schema, eventHandler);
    }

    /// Reads one table's columns, keys and indexes, reporting them through @p eventHandler.
    ///
    /// Extracted from the per-table body of @ref ReadAllTablesLegacy so a single table can be read
    /// without enumerating the whole catalog; both callers therefore share one implementation.
    ///
    /// @param stmt Statement to issue the ODBC catalog calls on.
    /// @param database Catalog the table belongs to; may be empty.
    /// @param tableSchema Schema the table belongs to; may be empty.
    /// @param tableName Table to describe.
    /// @param searchPatternEscape The driver's @c SQL_SEARCH_PATTERN_ESCAPE, queried once by the caller.
    /// @param eventHandler Receives the primary keys, foreign keys, indexes and columns.
    /// @param scope With @ref TableReadScope::ColumnsAndPrimaryKey the foreign-key and index
    ///              queries are skipped and no foreign-key or index event is raised.
    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    void ReadOneTableLegacy(SqlStatement& stmt,
                            std::string_view database,
                            std::string const& tableSchema,
                            std::string const& tableName,
                            std::string_view searchPatternEscape,
                            EventHandler& eventHandler,
                            TableReadScope scope)
    {
        auto const fullyQualifiedTableName = FullyQualifiedTableName {
            .catalog = std::string(database),
            .schema = tableSchema,
            .table = tableName,
        };

        auto const primaryKeys = AllPrimaryKeys(stmt, fullyQualifiedTableName);
        eventHandler.OnPrimaryKeys(tableName, primaryKeys);

        auto const uniqueColumns = AllUniqueColumns(stmt, fullyQualifiedTableName);
        auto const identityColumns = AllIdentityColumns(stmt, fullyQualifiedTableName);

        // Declared outside the scope check: the column loop below marks foreign-key columns from it.
        std::vector<ForeignKeyConstraint> foreignKeys;
        if (scope == TableReadScope::Full)
        {
            // Not the public AllForeignKeysFrom/To: the caller found the schema there already, so it is not asked again.
            foreignKeys = AllForeignKeys(stmt, FullyQualifiedTableName {}, fullyQualifiedTableName);
            std::vector<ForeignKeyConstraint> const incomingForeignKeys =
                AllForeignKeys(stmt, fullyQualifiedTableName, FullyQualifiedTableName {});

            for (auto const& foreignKey: foreignKeys)
                eventHandler.OnForeignKey(foreignKey);

            for (auto const& foreignKey: incomingForeignKeys)
                eventHandler.OnExternalForeignKey(foreignKey);

            auto const indexes = AllIndexes(stmt, fullyQualifiedTableName, primaryKeys);
            eventHandler.OnIndexes(indexes);
        }

        auto const keys = KeyContext {
            .primaryKeys = primaryKeys,
            .uniqueColumns = uniqueColumns,
            .identityColumns = identityColumns,
            .foreignKeys = foreignKeys,
        };
        if (auto const* catalog = SqlCatalogOf(stmt))
        {
            ReadColumnsThroughSqlCatalog(stmt, *catalog, tableSchema, tableName, keys, eventHandler);
            eventHandler.OnTableEnd();
            return;
        }

        // SQLColumns takes the schema and table names as search patterns, in which '_' and '%' are
        // wildcards: escaped, a table named "a_b" does not also report the columns of a table "aXb".
        // A driver without an escape gets the names as they are.
        auto const schemaPattern = EscapeSearchPattern(tableSchema, searchPatternEscape).value_or(tableSchema);
        auto const tablePattern = EscapeSearchPattern(tableName, searchPatternEscape).value_or(tableName);

        auto const declaredDefaults = ReadDeclaredColumnDefaults(stmt, tableSchema, tableName);
        auto columnStmt = SqlStatement { stmt.Connection() };
        auto const sqlResult = Driver::OpenCatalog(columnStmt.DriverHandle(),
                                                   { .kind = Driver::SqlCatalogRequest::Kind::Columns,
                                                     .catalog = database,
                                                     .schema = schemaPattern,
                                                     .table = tablePattern,
                                                     .foreignCatalog = {},
                                                     .foreignSchema = {},
                                                     .foreignTable = {},
                                                     .uniqueOnly = false,
                                                     .wideText = columnStmt.Connection().AcceptsWideQueryText() });
        if (!Succeeded(sqlResult))
            throw std::runtime_error(std::format("SQLColumns failed: {}", columnStmt.LastError()));

        // ODBC SQLColumns should return 18 columns per the spec.
        // However, some drivers may return fewer columns. Track the actual column count
        // to avoid accessing non-existent columns which causes ODBC errors.
        auto columnCursor = SqlResultCursor(columnStmt);
        auto const numColumns = columnCursor.NumColumnsAffected();
        auto const serverType = stmt.Connection().ServerType();

        while (columnCursor.FetchRow())
        {
            // Per row, not hoisted: foreignKeyConstraint is the one field written only conditionally,
            // so a reused instance would carry a previous column's constraint onto every column after
            // it, reporting isForeignKey == false while still naming a foreign key. The MSSQL batched
            // path constructs per row for the same reason.
            Column column;

            // std::cerr << "DEBUG: FetchRow success for " << tableName << "\n";
            int type = 0;
            try
            {
                // A pattern holding a wildcard for the escape character also matches other tables.
                if (!SameCatalogName(GetNullableTextColumn(columnCursor, 2).value_or(""), tableSchema)
                    && !tableSchema.empty())
                    continue;
                if (!SameCatalogName(GetNullableTextColumn(columnCursor, 3).value_or(""), tableName))
                    continue;
                column.name = GetNullableTextColumn(columnCursor, 4).value_or("");
                type = columnCursor.GetColumn<int>(5); // DATA_TYPE
                column.dialectDependantTypeString = GetNullableTextColumn(columnCursor, 6).value_or("");
                // COLUMN_SIZE (column 7): see detail::CatalogColumnSize for the driver spellings of "unknown".
                column.size = detail::CatalogColumnSize(columnCursor.GetColumn<int>(7), column.dialectDependantTypeString);

                // 8 - bufferLength
                // DECIMAL_DIGITS is a signed SMALLINT, NULL where the digits do not apply. None of the three drivers
                // reports a negative value, but one would read as 0 rather than drop the column.
                auto const decimalDigits =
                    numColumns >= 9 ? columnCursor.GetNullableColumn<int16_t>(9).value_or(int16_t { 0 }) : int16_t { 0 };
                column.decimalDigits = static_cast<uint16_t>(std::max(decimalDigits, int16_t { 0 }));
            }
            catch (std::exception const&)
            {
                // std::cerr << "DEBUG: Exception reading column meta for table " << tableName << ": " << e.what() <<
                // "\n";
                continue;
            }

            // 10 - NUM_PREC_RADIX
            // 11 - NULLABLE
            if (numColumns >= 11)
            {
                try
                {
                    // NULLABLE is a SMALLINT: SQL_NO_NULLS (0), SQL_NULLABLE (1) or SQL_NULLABLE_UNKNOWN (2).
                    constexpr auto NoNulls = int16_t { 0 }; // the catalog's "no nulls"
                    column.isNullable = columnCursor.GetColumn<int16_t>(11) != NoNulls;
                }
                catch (std::exception&)
                {
                    column.isNullable = true;
                }
            }
            else
            {
                column.isNullable = true;
            }

            // 12 - REMARKS
            // 13 - COLUMN_DEF
            if (numColumns >= 13)
            {
                try
                {
                    column.defaultValue = GetNullableTextColumn(columnCursor, 13).value_or("");
                    if (auto const declared = declaredDefaults.find(column.name); declared != declaredDefaults.end())
                        column.defaultValue = declared->second;
                }
                catch (std::exception&)
                {
                    column.defaultValue = {};
                }
            }
            else
            {
                column.defaultValue = {};
            }

            // The catalog's DATA_TYPE code, mapped by the driver (CatalogColumnType), then onto the definition: for the
            // ODBC driver the same definitions MakeColumnTypeFromNative() gives each code, which its Statement.cpp pins.
            if (auto cType = ColumnTypeDefinitionOf(
                    Driver::CatalogColumnType(columnStmt.DriverHandle(), type), column.size, column.decimalDigits);
                cType.has_value())
                column.type = *cType;
            else
            {
                SqlLogger::GetLogger().OnError(SqlError::UNSUPPORTED_TYPE);
                throw std::runtime_error(std::format("Unsupported data type: {}", type));
            }

            if (serverType == SqlServerType::MICROSOFT_SQL
                && IsMssqlLegacyLobColumn(Driver::CatalogColumnType(columnStmt.DriverHandle(), type),
                                          column.dialectDependantTypeString))
                MarkAsLegacyLob(column.type);

            // MS SQL Server reports a float's precision in COLUMN_SIZE, not in DECIMAL_DIGITS.
            if (serverType == SqlServerType::MICROSOFT_SQL
                && std::holds_alternative<SqlColumnTypeDefinitions::Real>(column.type))
            {
                column.type = SqlColumnTypeDefinitions::Real { .precision = MssqlFloatPrecision(column.size) };
            }
            else
                ApplyTypeNameFixups(column);

            ApplyKeyProperties(column, keys);

            eventHandler.OnColumn(column);
        }

        eventHandler.OnTableEnd();
    }

    void ReadAllTablesLegacy(SqlStatement& stmt,
                             std::string_view database,
                             std::string_view schema,
                             EventHandler& eventHandler)
    {
        ZoneScopedN("SqlSchema::ReadAllTablesLegacy");
        if (!schema.empty())
            ZoneTextObject(schema);

        auto const tablesWithSchema = AllTables(stmt, database, schema);
        auto const escape = SearchPatternEscape(stmt);

        // Extract just table names for the EventHandler interface
        std::vector<std::string> tableNames;
        tableNames.reserve(tablesWithSchema.size());
        for (auto const& t: tablesWithSchema)
            tableNames.emplace_back(t.name);

        eventHandler.OnTables(tableNames);

        for (auto const& tableEntry: tablesWithSchema)
        {
            auto const& tableName = tableEntry.name;
            // Use the discovered schema, or fall back to the requested schema
            auto const& tableSchema = tableEntry.schema.empty() ? std::string(schema) : tableEntry.schema;

            if (tableName == "sqlite_sequence")
                continue;

            if (!eventHandler.OnTable(tableSchema, tableName))
                continue;

            ReadOneTableLegacy(stmt, database, tableSchema, tableName, escape, eventHandler, TableReadScope::Full);
        }
    }

    /// Lower-cases an ASCII identifier, for case-insensitive table-name lookup.
    std::string ToLowerCaseIdentifier(std::string_view text)
    {
        auto result = std::string(text);
        // Cast to unsigned char before std::tolower — passing a signed `char` with the high bit set
        // is undefined behaviour per the standard.
        std::ranges::transform(
            result, result.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
        return result;
    }

    /// Restores the catalog's own spelling of the table names a foreign key references.
    ///
    /// At least the SQLite driver reports referenced table names in lower case, so a constraint read
    /// back names a table that does not exist under that spelling. Both @ref ReadAllTables and
    /// @ref ReadTable route through here so the two cannot drift apart.
    ///
    /// @param foreignKeys Constraints to rewrite in place.
    /// @param tableNameCaseMap Lower-cased table name to the catalog's spelling.
    void ApplyForeignKeyTableNameCasing(std::vector<ForeignKeyConstraint>& foreignKeys,
                                        std::map<std::string, std::string> const& tableNameCaseMap)
    {
        auto const restore = [&](std::string& tableName) {
            if (auto const entry = tableNameCaseMap.find(ToLowerCaseIdentifier(tableName)); entry != tableNameCaseMap.end())
                tableName = entry->second;
        };

        for (auto& key: foreignKeys)
        {
            restore(key.primaryKey.table.table);
            restore(key.foreignKey.table.table);
        }
    }

    void CanonicalizeForeignKeys(std::vector<ForeignKeyConstraint>& foreignKeys)
    {
        // Order by (foreignKey {table, columns}, primaryKey {table, columns}) — a total,
        // driver-independent ordering. The comparator is passed explicitly because
        // ForeignKeyConstraint provides only operator< (not the full std::totally_ordered set that
        // std::ranges::sort's default projection requires). Each constraint within a table is unique
        // on this key, so the order is deterministic.
        std::ranges::sort(foreignKeys, [](ForeignKeyConstraint const& a, ForeignKeyConstraint const& b) { return a < b; });
    }

    std::optional<std::string> EscapeSearchPattern(std::string_view name, std::string_view escape)
    {
        if (escape.empty())
            return std::nullopt;

        auto result = std::string {};
        result.reserve(name.size());
        while (!name.empty())
        {
            if (name.starts_with(escape))
            {
                result += '_';
                name.remove_prefix(escape.size());
                continue;
            }
            if (name.front() == '_' || name.front() == '%')
                result += escape;
            result += name.front();
            name.remove_prefix(1);
        }
        return result;
    }

    namespace
    {
        /// @ref FindTablesNamed with the driver's search-pattern escape already queried, in a schema
        /// @ref HasReadableSchema has found readable.
        /// @param escape The driver's @c SQL_SEARCH_PATTERN_ESCAPE string.
        std::optional<std::vector<TableWithSchema>> FindTablesNamedWithEscape(SqlStatement& stmt,
                                                                              std::string_view database,
                                                                              std::string_view schema,
                                                                              std::string_view name,
                                                                              std::string_view escape)
        {
            // Deliberately not SQL_ATTR_METADATA_ID: none of the supported drivers honours it usefully.
            // The SQLite driver ignores it (still matching a pattern), the SQL Server driver returns no
            // rows unless a schema is given and none for a quoted name, and psqlodbc returns no rows at
            // all — and none of them reports an error that a fallback could act on.
            return EscapeSearchPattern(name, escape).transform([&](std::string const& pattern) {
                auto tables = AllTablesOfReadableSchema(stmt, database, schema, pattern);
                std::erase_if(tables, [&](TableWithSchema const& table) { return !SameCatalogName(table.name, name); });
                return tables;
            });
        }

        /// @ref ResolveTable with the driver's search-pattern escape already queried, in a schema
        /// @ref HasReadableSchema has found readable.
        /// @param escape The driver's @c SQL_SEARCH_PATTERN_ESCAPE string.
        std::optional<ResolvedTable> ResolveTableWithEscape(SqlStatement& stmt,
                                                            FullyQualifiedTableName const& table,
                                                            std::string_view escape)
        {
            auto const requestedName = ToLowerCaseIdentifier(table.table);
            auto const pick = [&](std::vector<TableWithSchema> const& candidates,
                                  TableResolutionStep step) -> std::optional<ResolvedTable> {
                auto const entry = std::ranges::find_if(candidates, [&](TableWithSchema const& candidate) {
                    return ToLowerCaseIdentifier(candidate.name) == requestedName;
                });
                if (entry == candidates.end())
                    return std::nullopt;
                return ResolvedTable { .table = *entry, .step = step };
            };
            auto const lookUp = [&](std::string_view name, TableResolutionStep step) {
                return FindTablesNamedWithEscape(stmt, table.catalog, table.schema, name, escape)
                    .and_then([&](std::vector<TableWithSchema> const& candidates) { return pick(candidates, step); });
            };

            if (auto resolved = lookUp(table.table, TableResolutionStep::Exact))
                return resolved;

            auto const folded = stmt.Connection().QueryFormatter().FoldUnquotedIdentifier(table.table);
            if (folded != table.table)
                if (auto resolved = lookUp(folded, TableResolutionStep::Folded))
                    return resolved;

            return pick(AllTablesOfReadableSchema(stmt, table.catalog, table.schema), TableResolutionStep::FullListing);
        }
    } // namespace

    std::optional<std::vector<TableWithSchema>> FindTablesNamed(SqlStatement& stmt,
                                                                std::string_view database,
                                                                std::string_view schema,
                                                                std::string_view name)
    {
        auto const escape = SearchPatternEscape(stmt);
        if (!HasReadableSchema(stmt, schema))
            return EscapeSearchPattern(name, escape).transform([](std::string const& /*pattern*/) {
                return std::vector<TableWithSchema> {};
            });
        return FindTablesNamedWithEscape(stmt, database, schema, name, escape);
    }

    std::optional<ResolvedTable> ResolveTable(SqlStatement& stmt, FullyQualifiedTableName const& table)
    {
        if (!HasReadableSchema(stmt, table.schema))
            return std::nullopt;
        return ResolveTableWithEscape(stmt, table, SearchPatternEscape(stmt));
    }

} // namespace detail

namespace
{
    /// Schemas that hold system objects rather than user tables, matched case-insensitively.
    constexpr auto SystemSchemaNames = std::array { "sys"sv, "information_schema"sv, "guest"sv };

    /// Prefixes of schemas that hold system objects (SQL Server roles, PostgreSQL catalogs).
    constexpr auto SystemSchemaPrefixes = std::array { "db_"sv, "pg_"sv };

    bool IsSystemSchema(std::string_view schema)
    {
        auto const lowerCaseSchema = detail::ToLowerCaseIdentifier(schema);
        return std::ranges::contains(SystemSchemaNames, std::string_view { lowerCaseSchema })
               || std::ranges::any_of(SystemSchemaPrefixes,
                                      [&](std::string_view prefix) { return lowerCaseSchema.starts_with(prefix); });
    }
} // namespace

namespace
{
    /// Restores the catalog's own spelling of the table names @p table's foreign keys refer to.
    ///
    /// Asks the catalog once per distinct referenced table, in that table's own schema (the
    /// requested one when the driver reports none), rather than listing every table.
    ///
    /// @param stmt The statement to run the catalog calls on.
    /// @param catalog The catalog @p table was read from.
    /// @param requestedSchema The schema @p table was requested in.
    /// @param escape The driver's @c SQL_SEARCH_PATTERN_ESCAPE string.
    /// @param table The table description to rewrite in place; its own name is already the catalog's.
    void RestoreReferencedTableCasing(SqlStatement& stmt,
                                      std::string_view catalog,
                                      std::string_view requestedSchema,
                                      std::string_view escape,
                                      Table& table)
    {
        // (schema, lower-cased name) -> the catalog's spelling, or nullopt if the catalog has none.
        using SpellingKey = std::pair<std::string, std::string>;
        auto spellings = std::map<SpellingKey, std::optional<std::string>> {};
        for (auto const& schema: { std::string(requestedSchema), table.schema })
            spellings[SpellingKey { schema, detail::ToLowerCaseIdentifier(table.name) }] = table.name;

        auto const restore = [&](FullyQualifiedTableName& reference) {
            auto schema = reference.schema.empty() ? std::string(requestedSchema) : reference.schema;
            auto const [entry, inserted] =
                spellings.try_emplace(SpellingKey { schema, detail::ToLowerCaseIdentifier(reference.table) });
            if (inserted)
                entry->second = detail::ResolveTableWithEscape(stmt,
                                                               FullyQualifiedTableName { .catalog = std::string(catalog),
                                                                                         .schema = std::move(schema),
                                                                                         .table = reference.table },
                                                               escape)
                                    .transform([](detail::ResolvedTable const& resolved) { return resolved.table.name; });
            if (entry->second)
                reference.table = *entry->second;
        };

        for (auto* const foreignKeys: { &table.foreignKeys, &table.externalForeignKeys })
            for (auto& key: *foreignKeys)
            {
                restore(key.primaryKey.table);
                restore(key.foreignKey.table);
            }
    }
} // namespace

std::vector<std::string> AllUserSchemas(SqlStatement& stmt, std::string_view database)
{
    auto schemas = std::set<std::string> {};
    for (auto& table: AllTables(stmt, database, {}))
        if (!IsSystemSchema(table.schema))
            schemas.insert(std::move(table.schema));
    return { schemas.begin(), schemas.end() };
}

void ReadAllTables(SqlStatement& stmt, std::string_view database, std::string_view schema, EventHandler& eventHandler)
{
    ZoneScopedN("SqlSchema::ReadAllTables(EventHandler)");
    if (!schema.empty())
        ZoneTextObject(schema);

    // For dialects with a batched whole-database introspection fast path (MS SQL Server),
    // delegate to it. It drives the SAME EventHandler virtuals in the SAME order as the legacy
    // per-table loop, so downstream Table construction is identical. All other dialects
    // (SQLite, PostgreSQL) keep the per-table catalog path unchanged.
    if (stmt.Connection().QueryFormatter().SupportsBatchedSchemaIntrospection())
        detail::ReadAllTablesBatchedMssql(stmt, database, schema, eventHandler);
    else
        detail::ReadAllTablesLegacy(stmt, database, schema, eventHandler);
}

TableList ReadAllTables(SqlStatement& stmt,
                        std::string_view database,
                        std::string_view schema,
                        ReadAllTablesCallback callback,
                        TableReadyCallback tableReadyCallback,
                        TableFilterPredicate tableFilter)
{
    ZoneScopedN("SqlSchema::ReadAllTables");
    if (!schema.empty())
        ZoneTextObject(schema);

    TableList tables;
    std::map<std::string, std::string> tableNameCaseMap;

    struct StreamingEventHandler: public SqlSchema::EventHandler
    {
        TableList& tables;
        std::map<std::string, std::string>& tableNameCaseMap;
        ReadAllTablesCallback callback;
        TableReadyCallback tableReadyCallback;
        TableFilterPredicate tableFilter;
        std::string_view schema;
        size_t currentlyProcessedTablesCount = 0;
        size_t totalTableCount = 0;

        StreamingEventHandler(TableList& tables,
                              std::map<std::string, std::string>& caseMap,
                              ReadAllTablesCallback progressCallback,
                              TableReadyCallback readyCallback,
                              TableFilterPredicate filterPredicate,
                              std::string_view schemaName):
            tables { tables },
            tableNameCaseMap { caseMap },
            callback { std::move(progressCallback) },
            tableReadyCallback { std::move(readyCallback) },
            tableFilter { std::move(filterPredicate) },
            schema { schemaName }
        {
        }

        void OnTables(std::vector<std::string> const& tableNames) override
        {
            totalTableCount = tableNames.size();

            // Build case map for ALL tables upfront for FK fixup.
            // This is necessary because filtered tables may still be referenced by foreign keys,
            // and the FK fixup code needs to resolve their original casing.
            for (auto const& name: tableNames)
                tableNameCaseMap[ToLowerCaseInline(name)] = name;
        }

      private:
        static std::string ToLowerCaseInline(std::string_view str)
        {
            std::string result(str);
            std::ranges::transform(result, result.begin(), [](char c) {
                return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            });
            return result;
        }

      public:
        bool OnTable(std::string_view tableSchema, std::string_view table) override
        {
            ++currentlyProcessedTablesCount;
            if (callback)
                callback(table, currentlyProcessedTablesCount, totalTableCount);

            // Apply filter predicate - skip reading detailed schema if table doesn't match
            if (tableFilter && !tableFilter(tableSchema, table))
                return false;

            tables.emplace_back(Table { .schema = std::string(tableSchema), .name = std::string(table) });
            return true;
        }

        void OnTableEnd() override
        {
            if (tables.empty())
                return;

            auto& completedTable = tables.back();

            // Normalize FK array order so backup metadata is deterministic regardless of which
            // reader (legacy vs batched) and which driver/collation produced it. FK creation is
            // order-independent on restore.
            detail::CanonicalizeForeignKeys(completedTable.foreignKeys);
            detail::CanonicalizeForeignKeys(completedTable.externalForeignKeys);

            // If a table-ready callback is provided, invoke it with the completed table
            if (tableReadyCallback)
            {
                // Make a copy since we need to keep the table in the list for later processing
                Table tableCopy = completedTable;
                tableReadyCallback(std::move(tableCopy));
            }
        }

        void OnColumn(SqlSchema::Column const& column) override
        {
            tables.back().columns.emplace_back(column);
        }

        void OnPrimaryKeys(std::string_view /*table*/, std::vector<std::string> const& columns) override
        {
            tables.back().primaryKeys = columns;
        }

        void OnForeignKey(SqlSchema::ForeignKeyConstraint const& foreignKeyConstraint) override
        {
            tables.back().foreignKeys.emplace_back(foreignKeyConstraint);
        }

        void OnExternalForeignKey(SqlSchema::ForeignKeyConstraint const& foreignKeyConstraint) override
        {
            tables.back().externalForeignKeys.emplace_back(foreignKeyConstraint);
        }

        void OnIndexes(std::vector<SqlSchema::IndexDefinition> const& indexes) override
        {
            tables.back().indexes = indexes;
        }
    } eventHandler { tables, tableNameCaseMap, std::move(callback), std::move(tableReadyCallback), std::move(tableFilter),
                     schema };
    ReadAllTables(stmt, database, schema, eventHandler);

    // Fixup table names in foreign keys
    // (Because at least Sqlite returns them in lowercase)
    for (auto& table: tables)
    {
        detail::ApplyForeignKeyTableNameCasing(table.foreignKeys, tableNameCaseMap);
        detail::ApplyForeignKeyTableNameCasing(table.externalForeignKeys, tableNameCaseMap);
    }

    return tables;
}

std::optional<Table> ReadTable(SqlStatement& stmt, FullyQualifiedTableName const& table, TableReadScope scope)
{
    ZoneScopedN("SqlSchema::ReadTable");
    ZoneTextObject(table.table);

    /// Collects the events for one table into a Table description.
    struct SingleTableEventHandler final: EventHandler
    {
        Table table;

        void OnTables(std::vector<std::string> const& /*tables*/) override {}
        bool OnTable(std::string_view /*schema*/, std::string_view /*table*/) override
        {
            return true;
        }
        void OnPrimaryKeys(std::string_view /*table*/, std::vector<std::string> const& columns) override
        {
            table.primaryKeys = columns;
        }
        void OnForeignKey(ForeignKeyConstraint const& constraint) override
        {
            table.foreignKeys.emplace_back(constraint);
        }
        void OnExternalForeignKey(ForeignKeyConstraint const& constraint) override
        {
            table.externalForeignKeys.emplace_back(constraint);
        }
        void OnColumn(Column const& column) override
        {
            table.columns.emplace_back(column);
        }
        void OnIndexes(std::vector<IndexDefinition> const& indexes) override
        {
            table.indexes = indexes;
        }
        void OnTableEnd() override
        {
            // Match ReadAllTables, whose output is compared byte-for-byte against backup metadata.
            detail::CanonicalizeForeignKeys(table.foreignKeys);
            detail::CanonicalizeForeignKeys(table.externalForeignKeys);
        }
    };

    // Resolve against the catalog first. This settles existence before any per-table query runs —
    // so an absent table is distinguished from one whose column metadata cannot be read — and
    // reports the schema and name spelling the catalog actually holds rather than echoing the
    // caller's (whose schema is empty when it means "the connection default").
    // Queried once for every catalog lookup of this table and the tables its foreign keys name, as is whether its
    // schema is there: every table this reads is in that schema.
    if (!HasReadableSchema(stmt, table.schema))
        return std::nullopt;
    auto const escape = SearchPatternEscape(stmt);
    auto const resolved = detail::ResolveTableWithEscape(stmt, table, escape);
    if (!resolved)
        return std::nullopt;
    auto const& entry = resolved->table;

    auto handler = SingleTableEventHandler {};
    handler.table.schema = entry.schema.empty() ? std::string(table.schema) : entry.schema;
    handler.table.name = entry.name;

    detail::ReadOneTableLegacy(stmt, table.catalog, handler.table.schema, entry.name, escape, handler, scope);

    // SQL Server's catalog functions name every table as its catalog spells it; a driver such as
    // SQLite's reports a foreign-key target as its REFERENCES clause wrote it, so only those need the lookups.
    if (scope == TableReadScope::Full && stmt.Connection().ServerType() != SqlServerType::MICROSOFT_SQL)
        RestoreReferencedTableCasing(stmt, table.catalog, table.schema, escape, handler.table);

    return std::move(handler.table);
}

std::vector<ForeignKeyConstraint> AllForeignKeysTo(SqlStatement& stmt, FullyQualifiedTableName const& table)
{
    ZoneScopedN("SqlSchema::AllForeignKeysTo");
    ZoneTextObject(table.table);
    if (!HasReadableSchema(stmt, table.schema))
        return {};
    return AllForeignKeys(stmt, table, FullyQualifiedTableName {});
}

std::vector<ForeignKeyConstraint> AllForeignKeysFrom(SqlStatement& stmt, FullyQualifiedTableName const& table)
{
    ZoneScopedN("SqlSchema::AllForeignKeysFrom");
    ZoneTextObject(table.table);
    if (!HasReadableSchema(stmt, table.schema))
        return {};
    return AllForeignKeys(stmt, FullyQualifiedTableName {}, table);
}

SqlCreateTablePlan MakeCreateTablePlan(Table const& tableDescription)
{
    auto plan = SqlCreateTablePlan {};

    plan.tableName = tableDescription.name;

    for (auto const& columnDescription: tableDescription.columns)
    {
        // Extract per-column foreign key reference for single-column foreign keys.
        auto const foreignKeyRef = [&]() -> std::optional<SqlForeignKeyReferenceDefinition> {
            if (!columnDescription.foreignKeyConstraint)
                return std::nullopt;

            auto const& fkConstraint = *columnDescription.foreignKeyConstraint;
            // Only populate per-column foreign key for single-column constraints
            if (fkConstraint.foreignKey.columns.size() == 1 && fkConstraint.primaryKey.columns.size() == 1)
            {
                return SqlForeignKeyReferenceDefinition {
                    .tableName = fkConstraint.primaryKey.table.table,
                    .columnName = fkConstraint.primaryKey.columns.front(),
                };
            }
            return std::nullopt;
        }();

        auto columnDecl = SqlColumnDeclaration {
            .name = columnDescription.name,
            .type = columnDescription.type,
            .primaryKey =
                [&] {
                    if (columnDescription.isAutoIncrement)
                        return SqlPrimaryKeyType::AUTO_INCREMENT;

                    if (columnDescription.isPrimaryKey)
                        return SqlPrimaryKeyType::MANUAL;

                    return SqlPrimaryKeyType::NONE;
                }(),
            .foreignKey = foreignKeyRef,
            .required = !columnDescription.isNullable,
            .unique = columnDescription.isUnique,
            .defaultValue = columnDescription.defaultValue,
            .index = false,
            .primaryKeyIndex = [&]() -> uint16_t {
                auto const it = std::ranges::find(tableDescription.primaryKeys, columnDescription.name);
                if (it != tableDescription.primaryKeys.end())
                    return static_cast<uint16_t>(std::distance(tableDescription.primaryKeys.begin(), it) + 1);
                return 0;
            }(),
        };

        plan.columns.emplace_back(std::move(columnDecl));
    }

    for (auto const& fk: tableDescription.foreignKeys)
    {
        plan.foreignKeys.emplace_back(SqlCompositeForeignKeyConstraint {
            .columns = fk.foreignKey.columns,
            .referencedTableName = fk.primaryKey.table.table,
            .referencedColumns = fk.primaryKey.columns,
        });
    }

    return plan;
}

std::vector<SqlCreateTablePlan> MakeCreateTablePlan(TableList const& tableDescriptions)
{
    auto result = std::vector<SqlCreateTablePlan>();

    for (auto const& tableDescription: tableDescriptions)
        result.emplace_back(MakeCreateTablePlan(tableDescription));

    return result;
}

} // namespace Lightweight::SqlSchema
