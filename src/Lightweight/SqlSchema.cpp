// SPDX-License-Identifier: Apache-2.0

#include "AsciiCase.hpp"
#include "DataBinder/StdStringView.hpp"
#include "DataBinder/UnicodeConverter.hpp"
#include "Driver/Dispatch.hpp"
#include "SqlColumnText.hpp"
#include "SqlColumnTypeDefinitions.hpp"
#include "SqlError.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlSchema.hpp"
#include "SqlStatement.hpp"
#include "SqlTextScan.hpp"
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
#include <limits>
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

using ::Lightweight::detail::ContainsKeyword;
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

    /// The PostgreSQL types, as the driver names them, whose columns are described without losing the type.
    constexpr auto DescribedPostgreSqlTypes = std::array {
        "int2"sv,
        "int4"sv,
        "int8"sv,
        "smallserial"sv,
        "serial"sv,
        "bigserial"sv,
        "float4"sv,
        "float8"sv,
        "numeric"sv,
        "decimal"sv,
        "money"sv,
        "bool"sv,
        "char"sv,
        "bpchar"sv,
        "varchar"sv,
        "text"sv,
        "name"sv,
        "bytea"sv,
        "uuid"sv,
        "date"sv,
        "time"sv,
        "timestamp"sv,
        "timestamptz"sv,
        "timestamp without time zone"sv,
        "timestamp with time zone"sv,
        "oid"sv,
        "bit"sv,
        "varbit"sv,
    };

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
        return Lightweight::detail::EqualsIgnoreAsciiCase(a, b);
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

    std::vector<std::string> AllPrimaryKeys(SqlStatement& stmt, FullyQualifiedTableName const& table);

    /// The action SQLite's @c foreign_key_list names.
    /// @param action The name, such as @c "SET NULL".
    /// @return The action.
    [[nodiscard]] SqlForeignKeyAction SqliteForeignKeyAction(std::string_view action) noexcept
    {
        using enum SqlForeignKeyAction;
        constexpr auto Actions = std::array {
            std::pair { "CASCADE"sv, Cascade },
            std::pair { "RESTRICT"sv, Restrict },
            std::pair { "SET NULL"sv, SetNull },
            std::pair { "SET DEFAULT"sv, SetDefault },
        };
        for (auto const& [name, value]: Actions)
            if (name == action)
                return value;
        return NoAction;
    }

    /// The action a rule of @c SQLForeignKeys stands for.
    /// @param rule The value of @c UPDATE_RULE or @c DELETE_RULE.
    /// @return The action.
    [[nodiscard]] constexpr SqlForeignKeyAction CatalogForeignKeyAction(int rule) noexcept
    {
        using enum SqlForeignKeyAction;
        // SQL_CASCADE, SQL_RESTRICT, SQL_SET_NULL, SQL_NO_ACTION, SQL_SET_DEFAULT
        constexpr auto Actions = std::array { Cascade, Restrict, SetNull, NoAction, SetDefault };
        return rule >= 0 && std::cmp_less(rule, Actions.size()) ? Actions[static_cast<std::size_t>(rule)] : NoAction;
    }

    /// The action a rule of @c sys.foreign_keys stands for.
    /// @param rule The value of @c delete_referential_action or @c update_referential_action.
    /// @return The action.
    [[nodiscard]] constexpr SqlForeignKeyAction MssqlForeignKeyAction(int rule) noexcept
    {
        using enum SqlForeignKeyAction;
        constexpr auto Actions = std::array { NoAction, Cascade, SetNull, SetDefault };
        return rule >= 0 && std::cmp_less(rule, Actions.size()) ? Actions[static_cast<std::size_t>(rule)] : NoAction;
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
            std::string onUpdate;
            std::string onDelete;
        };
        auto byId = std::map<int, std::vector<Row>> {};
        auto idOrder = std::vector<int> {};
        while (cursor.FetchRow())
        {
            // 0 id, 1 seq, 2 table, 3 from, 4 to, 5 on_update, 6 on_delete, 7 match
            auto const id = cursor.GetColumn<int>(1);
            auto row = Row {};
            row.seq = cursor.GetColumn<int>(2);
            row.targetTable = GetTextColumn(cursor, 3);
            row.fkColumn = GetTextColumn(cursor, 4);
            row.pkColumn = GetNullableTextColumn(cursor, 5).value_or("");
            row.onUpdate = GetNullableTextColumn(cursor, 6).value_or("");
            row.onDelete = GetNullableTextColumn(cursor, 7).value_or("");
            if (!byId.contains(id))
                idOrder.push_back(id);
            byId[id].push_back(std::move(row));
        }

        // A statement of its own: the cursor above may still be open on @p stmt.
        auto parentStmt = std::optional<SqlStatement> {};
        auto const parentStatement = [&]() -> SqlStatement& {
            if (!parentStmt)
                parentStmt.emplace(stmt.Connection());
            return *parentStmt;
        };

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
                .onDelete = SqliteForeignKeyAction(rows.front().onDelete),
                .onUpdate = SqliteForeignKeyAction(rows.front().onUpdate),
            };
            // `REFERENCES parent` without a column list means the primary key of the parent.
            auto const primaryKey = rows.front().pkColumn.empty() ? AllPrimaryKeys(parentStatement(), fk.primaryKey.table)
                                                                  : std::vector<std::string> {};
            for (auto const index: std::views::iota(std::size_t { 0 }, rows.size()))
            {
                auto& row = rows[index];
                fk.foreignKey.columns.push_back(std::move(row.fkColumn));
                if (index < primaryKey.size())
                    row.pkColumn = primaryKey[index];
                fk.primaryKey.columns.push_back(std::move(row.pkColumn));
            }
            result.push_back(std::move(fk));
        }
        return result;
    }

    /// Names the columns of keys that refer to a table without naming any, which means its primary key. The SQLite ODBC
    /// driver does not say which columns these are.
    /// @param stmt The statement whose connection reads the primary keys (on a statement of its own).
    /// @param[in,out] foreignKeys The keys.
    void NameReferencedColumns(SqlStatement& stmt, std::vector<ForeignKeyConstraint>& foreignKeys)
    {
        auto primaryKeys = std::map<FullyQualifiedTableName, std::vector<std::string>> {};
        for (auto& [table, columns]: foreignKeys | std::views::transform(&ForeignKeyConstraint::primaryKey))
        {
            if (!std::ranges::all_of(columns, &std::string::empty))
                continue;
            auto const [entry, isFirst] = primaryKeys.try_emplace(table);
            if (isFirst)
            {
                auto keyStmt = SqlStatement { stmt.Connection() };
                entry->second = AllPrimaryKeys(keyStmt, table);
            }
            if (entry->second.size() == columns.size())
                columns = entry->second;
        }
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
        auto actions = std::map<ConstraintKey, std::pair<SqlForeignKeyAction /*update*/, SqlForeignKeyAction /*delete*/>> {};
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
            constexpr auto NoActionRule = int16_t { 3 }; // SQL_NO_ACTION
            auto const updateRule =
                numColumns >= 11 ? cursor.GetNullableColumn<int16_t>(10).value_or(NoActionRule) : NoActionRule;
            auto const deleteRule =
                numColumns >= 11 ? cursor.GetNullableColumn<int16_t>(11).value_or(NoActionRule) : NoActionRule;
            // FK_NAME is column 12 in the ODBC spec; some drivers may not expose it.
            auto fkName = numColumns >= 12 ? GetNullableTextColumn(cursor, 12).value_or("") : std::string {};
            auto key = ConstraintKey {
                .fkName = std::move(fkName),
                .fkTable = inKeySchema(std::move(foreignKeyTable)),
                .pkTable = inKeySchema(std::move(primaryKeyTable)),
            };
            if (seen.insert(key).second)
                constraintOrder.push_back(key);
            actions[key] = { CatalogForeignKeyAction(updateRule), CatalogForeignKeyAction(deleteRule) };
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
            auto const& [onUpdate, onDelete] = actions.at(key);
            result.emplace_back(ForeignKeyConstraint {
                .foreignKey = {
                    .table = key.fkTable,
                    .columns = fromColumns,
                },
                .primaryKey = {
                    .table = key.pkTable,
                    .columns = toColumns,
                },
                .onDelete = onDelete,
                .onUpdate = onUpdate,
                // The SQL catalog has no names; it numbers the keys of a table.
                .name = catalog ? std::string {} : key.fkName,
            });
        }
        NameReferencedColumns(stmt, result);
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

    /// An index as the catalog describes it, the ones of keys and constraints included.
    struct CatalogIndex
    {
        /// The index. Its columns are complete unless it is partial.
        IndexDefinition definition;
        /// Whether it is the index of a UNIQUE constraint, where the catalog tells them apart (SQL Server).
        bool isUniqueConstraint = false;
    };

    /// Adds key columns, which arrive in the order of index and position, to the indexes of one table.
    class CatalogIndexCollector
    {
      public:
        /// One key column of an index.
        struct KeyColumn
        {
            /// The name of the index.
            std::string indexName;
            /// Whether the index is unique.
            bool isUnique = false;
            /// The column; empty for an expression.
            std::string columnName;
            /// Whether the column is in descending order.
            bool isDescending = false;
            /// Whether the index has a filter.
            bool hasFilter = false;
            /// Whether the index belongs to a UNIQUE constraint.
            bool isUniqueConstraint = false;
            /// What else sets the index apart (see IndexDefinition::peculiarity).
            std::string peculiarity {};
        };

        /// Adds the next key column.
        /// @param key The key column.
        void Add(KeyColumn key)
        {
            if (_indexes.empty() || _indexes.back().definition.name != key.indexName)
                _indexes.push_back(CatalogIndex {
                    .definition = IndexDefinition { .name = std::move(key.indexName),
                                                    .columns = {},
                                                    .isUnique = key.isUnique,
                                                    .peculiarity = std::move(key.peculiarity) },
                    .isUniqueConstraint = key.isUniqueConstraint,
                });
            auto& definition = _indexes.back().definition;
            definition.isPartial = definition.isPartial || key.hasFilter || key.columnName.empty();
            if (key.columnName.empty())
            {
                definition.hasExpression = true;
                return;
            }
            if (key.isDescending)
                definition.descendingColumns.push_back(key.columnName);
            definition.columns.push_back(std::move(key.columnName));
        }

        /// @return The indexes.
        [[nodiscard]] std::vector<CatalogIndex> Take()
        {
            return std::exchange(_indexes, {});
        }

      private:
        std::vector<CatalogIndex> _indexes;
    };

    /// The columns that are unique on their own: those of unique indexes on one column, without a filter.
    /// @param indexes The indexes of a table.
    /// @return The columns.
    [[nodiscard]] std::vector<std::string> UniqueColumnsOf(std::vector<CatalogIndex> const& indexes)
    {
        auto columns = std::vector<std::string> {};
        for (auto const& [definition, _]: indexes)
            if (definition.isUnique && !definition.isPartial && definition.columns.size() == 1)
                columns.push_back(definition.columns.front());
        return columns;
    }

    /// The indexes to report for a table: all but the one of the primary key, and but those of UNIQUE constraints on one
    /// column, which the column carries.
    /// @param indexes The indexes of the table.
    /// @param primaryKeys The primary-key columns.
    /// @return The indexes, in order.
    [[nodiscard]] std::vector<IndexDefinition> ReportedIndexes(std::vector<CatalogIndex> const& indexes,
                                                               std::vector<std::string> const& primaryKeys)
    {
        auto result = std::vector<IndexDefinition> {};
        for (auto const& [definition, isUniqueConstraint]: indexes)
        {
            auto const isKeyIndex = !definition.isPartial && definition.columns.size() == primaryKeys.size()
                                    && std::ranges::equal(definition.columns, primaryKeys, SameCatalogName);
            if (isKeyIndex || (isUniqueConstraint && definition.columns.size() == 1))
                continue;
            result.push_back(definition);
        }
        return result;
    }

    /// The part all queries for SQL Server's indexes share. A column with @c key_ordinal 0 is no key column: an included
    /// one, or the partitioning column that the server adds to an index of a partitioned table.
    constexpr auto MssqlIndexSource = R"(FROM sys.indexes i
                             INNER JOIN sys.tables t ON i.object_id = t.object_id
                             INNER JOIN sys.index_columns ic ON ic.object_id = i.object_id AND ic.index_id = i.index_id
                             INNER JOIN sys.columns c ON c.object_id = ic.object_id AND c.column_id = ic.column_id
                             WHERE i.type > 0 AND ic.key_ordinal > 0)"sv;

    /// The columns those queries read for a CatalogIndexCollector::KeyColumn.
    constexpr auto MssqlIndexColumns = R"(i.name,
                                    CAST(i.is_unique AS int),
                                    c.name,
                                    CAST(ic.is_descending_key AS int),
                                    CAST(i.has_filter AS int),
                                    CAST(i.is_unique_constraint AS int))"sv;

    /// Reads a CatalogIndexCollector::KeyColumn from the current row.
    /// @param cursor The rows.
    /// @param first The position of the index name; the other columns follow it.
    /// @param last The position of the last column there is; the members beyond keep their defaults.
    /// @return The key column.
    [[nodiscard]] CatalogIndexCollector::KeyColumn ReadIndexKeyColumn(SqlResultCursor& cursor,
                                                                      SqlColumnIndex first,
                                                                      SqlColumnIndex last)
    {
        auto const flag = [&](int offset) {
            auto const column = static_cast<SqlColumnIndex>(first + offset);
            return column <= last && cursor.GetNullableColumn<int>(column).value_or(0) != 0;
        };
        auto key = CatalogIndexCollector::KeyColumn {};
        // One statement each: the driver wants the columns read in ascending order.
        key.indexName = GetNullableTextColumn(cursor, first).value_or("");
        key.isUnique = flag(1);
        key.columnName = GetNullableTextColumn(cursor, static_cast<SqlColumnIndex>(first + 2)).value_or("");
        key.isDescending = flag(3);
        key.hasFilter = flag(4);
        key.isUniqueConstraint = flag(5);
        return key;
    }

    /// Reads the indexes of one table.
    /// @param stmt The statement whose connection reads them (on a statement of its own).
    /// @param table The table.
    /// @return The indexes, ordered by name; none when the catalog cannot be read, which is logged.
    [[nodiscard]] std::vector<CatalogIndex> AllIndexes(SqlStatement& stmt, FullyQualifiedTableName const& table)
    {
        try
        {
            auto indexStmt = SqlStatement { stmt.Connection() };
            auto collector = CatalogIndexCollector {};
            if (stmt.Connection().ServerType() == SqlServerType::MICROSOFT_SQL)
            {
                auto const sql = std::format("SELECT {} {} AND t.name = ? {} ORDER BY i.name, ic.key_ordinal",
                                             MssqlIndexColumns,
                                             MssqlIndexSource,
                                             table.schema.empty() ? ""sv : "AND SCHEMA_NAME(t.schema_id) = ?"sv);
                auto names = std::vector<std::string_view> { table.table };
                if (!table.schema.empty())
                    names.emplace_back(table.schema);
                auto cursor = ExecuteWithSysnameParameters(indexStmt, sql, names);
                while (cursor.FetchRow())
                    collector.Add(ReadIndexKeyColumn(cursor, 1, 6));
                return collector.Take();
            }

            auto const* catalog = SqlCatalogOf(indexStmt);
            auto const schema = catalog ? CatalogSchema(*catalog, table.schema) : std::string_view { table.schema };
            auto const query = stmt.Connection().QueryFormatter().IndexDefinitionsQuery(schema, table.table);
            if (query.empty())
                return {};
            auto cursor = indexStmt.ExecuteDirect(query);
            while (cursor.FetchRow())
            {
                auto key = ReadIndexKeyColumn(cursor, 1, 5);
                key.peculiarity = GetNullableTextColumn(cursor, 6).value_or("");
                collector.Add(std::move(key));
            }
            return collector.Take();
        }
        catch (std::exception const& error)
        {
            SqlLogger::GetLogger().OnWarning(
                std::format("Reading the indexes of {} failed; none are reported: {}", table.table, error.what()));
            return {};
        }
    }

    /// Selects the collation of the column @c c where it differs from that of the database.
    constexpr auto MssqlColumnCollation =
        "CASE WHEN c.collation_name <> CONVERT(sysname, DATABASEPROPERTYEX(DB_NAME(), 'Collation')) "
        "THEN c.collation_name END"sv;

    /// Selects which bound of the row's validity the column @c c holds; NULL on a server without such columns.
    constexpr auto MssqlColumnSystemPeriod = "COLUMNPROPERTY(c.object_id, c.name, 'GeneratedAlwaysType')"sv;

    /// Maps what @ref MssqlColumnSystemPeriod selects.
    /// @param generatedAlwaysType The value.
    /// @return The bound, or none.
    [[nodiscard]] constexpr SystemPeriod MssqlSystemPeriod(int generatedAlwaysType) noexcept
    {
        switch (generatedAlwaysType)
        {
            case 1:
                return SystemPeriod::RowStart;
            case 2:
                return SystemPeriod::RowEnd;
            default:
                return SystemPeriod::None;
        }
    }

    /// What the driver's column catalog does not tell about a column (see SqlQueryFormatter::ColumnDetailsQuery()).
    struct ColumnDetails
    {
        /// Whether the column is computed from others.
        bool isGenerated = false;
        /// How the column counts itself up, if it does.
        std::optional<SqlIdentityDefinition> identity;
        /// Whether its type has a length or a precision that the declaration leaves out.
        bool isUnlimited = false;
        /// The declared digits after the second of a timestamp.
        std::optional<std::uint8_t> fractionDigits {};
        /// The type as the declaration spells it.
        std::string declaredType {};
        /// The type, where the driver describes another one.
        std::optional<SqlColumnTypeDefinition> correctedType {};
        /// Whether its default draws from a sequence that belongs to the column, as that of a PostgreSQL SERIAL does, or
        /// it is an AUTOINCREMENT column of SQLite.
        bool countsWithOwnSequence = false;
        /// Its collation, where that is not the one of the database.
        std::string collation {};
        /// The bound of the row's validity it holds, if any.
        SystemPeriod systemPeriod = SystemPeriod::None;
    };

    /// Reads what the driver's column catalog does not tell about the columns of a SQL Server table.
    /// @param stmt The statement whose connection reads them (on a statement of its own).
    /// @param table The table.
    /// @return The details by column name.
    [[nodiscard]] std::map<std::string, ColumnDetails> MssqlColumnDetails(SqlStatement& stmt,
                                                                          FullyQualifiedTableName const& table)
    {
        auto const sql = std::format(R"(SELECT c.name, CAST(c.is_computed AS int), CAST(c.is_identity AS int),
                                               TRY_CAST(ident.seed_value AS bigint), TRY_CAST(ident.increment_value AS bigint),
                                               COALESCE(bt.name, ty.name), {}, {}
                                        FROM sys.columns c
                                        INNER JOIN sys.tables t ON c.object_id = t.object_id
                                        INNER JOIN sys.schemas s ON t.schema_id = s.schema_id
                                        INNER JOIN sys.types ty ON c.user_type_id = ty.user_type_id
                                        LEFT JOIN sys.types bt ON ty.system_type_id = bt.user_type_id
                                        LEFT JOIN sys.identity_columns ident
                                               ON ident.object_id = c.object_id AND ident.column_id = c.column_id
                                        WHERE t.name = ? {})",
                                     MssqlColumnCollation,
                                     MssqlColumnSystemPeriod,
                                     table.schema.empty() ? ""sv : "AND s.name = ?"sv);
        auto names = std::vector<std::string_view> { table.table };
        if (!table.schema.empty())
            names.emplace_back(table.schema);
        auto detailsStmt = SqlStatement { stmt.Connection() };
        auto cursor = ExecuteWithSysnameParameters(detailsStmt, sql, names);
        auto columns = std::map<std::string, ColumnDetails> {};
        while (cursor.FetchRow())
        {
            auto name = GetTextColumn(cursor, 1);
            auto details = ColumnDetails {};
            details.isGenerated = cursor.GetNullableColumn<int>(2).value_or(0) != 0;
            auto const isIdentity = cursor.GetNullableColumn<int>(3).value_or(0) != 0;
            auto const start = cursor.GetNullableColumn<int64_t>(4);
            auto const increment = cursor.GetNullableColumn<int64_t>(5);
            if (isIdentity)
                details.identity = SqlIdentityDefinition { .start = start.value_or(1), .increment = increment.value_or(1) };
            details.declaredType = GetNullableTextColumn(cursor, 6).value_or("");
            details.collation = GetNullableTextColumn(cursor, 7).value_or("");
            details.systemPeriod = MssqlSystemPeriod(cursor.GetNullableColumn<int>(8).value_or(0));
            columns.emplace(std::move(name), std::move(details));
        }
        return columns;
    }

    /// The size SQL Server's ODBC driver reports for `ntext` and `nvarchar(max)`.
    constexpr std::size_t LobSizeUnicode = 1073741823;

    /// The type of a column that holds text of any length: what `nvarchar(max)` is on SQL Server.
    constexpr auto UnlimitedText = SqlColumnTypeDefinitions::NVarchar { .size = LobSizeUnicode };

    /// The type of a PostgreSQL column whose driver describes another one: psqlODBC reports @c money as a float, an
    /// @c oid as a signed 32-bit integer, and a bit string with a length made up from its values.
    /// @param declaredType The type, as @c format_type spells it.
    /// @return The type; nothing where the driver's description holds.
    [[nodiscard]] std::optional<SqlColumnTypeDefinition> MisreportedPostgreSqlType(std::string_view declaredType)
    {
        using namespace SqlColumnTypeDefinitions;
        constexpr auto MoneyType = Decimal { .precision = 19, .scale = 2 };
        if (declaredType == "money")
            return MoneyType;
        if (declaredType == "oid")
            return Bigint {};
        if (declaredType == "bit varying")
            return UnlimitedText;
        for (auto const prefix: { "bit("sv, "bit varying("sv })
        {
            if (!declaredType.starts_with(prefix))
                continue;
            auto const digits = declaredType.substr(prefix.size());
            auto length = std::size_t {};
            if (std::from_chars(digits.data(), digits.data() + digits.size(), length).ec == std::errc {})
                return Varchar { .size = length };
        }
        return std::nullopt;
    }

    /// Reads what the driver's column catalog does not tell about the columns of a table.
    /// @param stmt The statement whose connection reads it (on a statement of its own).
    /// @param table The table.
    /// @return The details by column name; none when they cannot be read, which is logged.
    [[nodiscard]] std::map<std::string, ColumnDetails> AllColumnDetails(SqlStatement& stmt,
                                                                        FullyQualifiedTableName const& table)
    {
        try
        {
            if (stmt.Connection().ServerType() == SqlServerType::MICROSOFT_SQL)
                return MssqlColumnDetails(stmt, table);

            auto const* catalog = SqlCatalogOf(stmt);
            auto const schema = catalog ? CatalogSchema(*catalog, table.schema) : std::string_view { table.schema };
            auto const query = stmt.Connection().QueryFormatter().ColumnDetailsQuery(schema, table.table);
            auto columns = std::map<std::string, ColumnDetails> {};
            if (query.empty())
                return columns;
            auto detailsStmt = SqlStatement { stmt.Connection() };
            auto cursor = detailsStmt.ExecuteDirect(query);
            auto const tellsDeclaration = cursor.NumColumnsAffected() >= 10;
            while (cursor.FetchRow())
            {
                auto name = GetTextColumn(cursor, 1);
                auto details = ColumnDetails {};
                details.isGenerated = cursor.GetColumn<int>(2) != 0;
                auto const counting = cursor.GetColumn<int>(3);
                auto const start = cursor.GetNullableColumn<int64_t>(4);
                auto const increment = cursor.GetNullableColumn<int64_t>(5);
                details.isUnlimited = cursor.GetColumn<int>(6) != 0;
                if (auto const digits = cursor.GetNullableColumn<int>(7))
                    details.fractionDigits = static_cast<std::uint8_t>(*digits);
                if (counting != 0)
                    details.identity = SqlIdentityDefinition { .start = start.value_or(1),
                                                               .increment = increment.value_or(1),
                                                               .generatedAlways = counting == 2 };
                details.declaredType = GetNullableTextColumn(cursor, 8).value_or("");
                details.correctedType = MisreportedPostgreSqlType(details.declaredType);
                details.countsWithOwnSequence = cursor.GetNullableColumn<int>(9).value_or(0) != 0;
                if (tellsDeclaration)
                    details.countsWithOwnSequence =
                        ContainsKeyword(GetNullableTextColumn(cursor, 10).value_or(""), "AUTOINCREMENT");
                columns.emplace(std::move(name), std::move(details));
            }
            return columns;
        }
        catch (std::exception const& error)
        {
            SqlLogger::GetLogger().OnWarning(
                std::format("Reading the column details of {} failed; none are reported: {}", table.table, error.what()));
            return {};
        }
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
        std::string defaultValue;
        /// Whether the column is computed from others.
        bool isComputed = false;
        /// How the column counts itself up, if it does.
        std::optional<SqlIdentityDefinition> identity;
        /// Its collation, where that is not the one of the database.
        std::string collation;
        /// The bound of the row's validity it holds, if any.
        SystemPeriod systemPeriod = SystemPeriod::None;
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
            !schema.empty() ? std::format("WHERE s.name = {}", SqlQueryFormatter::SqlServer().StringLiteral(schema))
                            : std::string {};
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
        auto const schemaFilter = !schema.empty() ? std::format("WHERE SCHEMA_NAME(t.schema_id) = {}",
                                                                SqlQueryFormatter::SqlServer().StringLiteral(schema))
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
                                               dc.definition,
                                               CAST(c.is_computed AS int),
                                               TRY_CAST(ident.seed_value AS bigint),
                                               TRY_CAST(ident.increment_value AS bigint),
                                               {},
                                               {}
                                        FROM sys.columns c
                                        INNER JOIN sys.tables t ON c.object_id = t.object_id
                                        INNER JOIN sys.types ty ON c.user_type_id = ty.user_type_id
                                        LEFT JOIN sys.types bt ON ty.system_type_id = bt.user_type_id
                                        LEFT JOIN sys.default_constraints dc
                                               ON dc.parent_object_id = c.object_id
                                              AND dc.parent_column_id = c.column_id
                                        LEFT JOIN sys.identity_columns ident
                                               ON ident.object_id = c.object_id
                                              AND ident.column_id = c.column_id
                                        {}
                                        ORDER BY c.object_id, c.column_id)",
                                     MssqlColumnCollation,
                                     MssqlColumnSystemPeriod,
                                     schemaFilter);
        auto cursor = stmt.ExecuteDirect(sql);
        while (cursor.FetchRow())
        {
            auto const objectId = static_cast<int64_t>(cursor.GetColumn<int>(1));
            auto row = MssqlColumnRow {};
            row.name = GetNullableTextColumn(cursor, 3).value_or("");
            row.sysTypeName = GetNullableTextColumn(cursor, 4).value_or("");
            row.maxLength = cursor.GetNullableColumn<int>(5).value_or(0);
            row.precision = cursor.GetNullableColumn<int>(6).value_or(0);
            row.scale = cursor.GetNullableColumn<int>(7).value_or(0);
            row.isNullable = cursor.GetNullableColumn<int>(8).value_or(1) != 0;
            auto const isIdentity = cursor.GetNullableColumn<int>(9).value_or(0) != 0;
            row.defaultValue = GetNullableTextColumn(cursor, 10).value_or("");
            row.isComputed = cursor.GetNullableColumn<int>(11).value_or(0) != 0;
            auto const start = cursor.GetNullableColumn<int64_t>(12);
            auto const increment = cursor.GetNullableColumn<int64_t>(13);
            if (isIdentity)
                row.identity = SqlIdentityDefinition { .start = start.value_or(1), .increment = increment.value_or(1) };
            row.collation = GetNullableTextColumn(cursor, 14).value_or("");
            row.systemPeriod = MssqlSystemPeriod(cursor.GetNullableColumn<int>(15).value_or(0));
            data.columnsByObject[objectId].push_back(std::move(row));
        }
    }

    /// Query 2: primary-key columns, ordered by (object_id, key_ordinal).
    void LoadMssqlPrimaryKeys(SqlStatement& stmt, std::string_view schema, MssqlSchemaData& data)
    {
        auto const schemaFilter = !schema.empty() ? std::format("AND SCHEMA_NAME(t.schema_id) = {}",
                                                                SqlQueryFormatter::SqlServer().StringLiteral(schema))
                                                  : std::string {};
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
        auto const schemaFilter = !schema.empty() ? std::format("WHERE SCHEMA_NAME(pt.schema_id) = {}",
                                                                SqlQueryFormatter::SqlServer().StringLiteral(schema))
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
                                               fkc.constraint_column_id,
                                               fk.name,
                                               CAST(fk.delete_referential_action AS int),
                                               CAST(fk.update_referential_action AS int)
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
            std::string name;
            SqlForeignKeyAction onDelete { SqlForeignKeyAction::NoAction };
            SqlForeignKeyAction onUpdate { SqlForeignKeyAction::NoAction };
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
            auto constraintName = GetNullableTextColumn(cursor, 11).value_or("");
            auto const onDelete = MssqlForeignKeyAction(cursor.GetNullableColumn<int>(12).value_or(0));
            auto const onUpdate = MssqlForeignKeyAction(cursor.GetNullableColumn<int>(13).value_or(0));

            if (!byConstraint.contains(fkObjectId))
            {
                constraintOrder.push_back(fkObjectId);
                auto& acc = byConstraint[fkObjectId];
                acc.parentObjectId = parentObjectId;
                acc.name = std::move(constraintName);
                acc.onDelete = onDelete;
                acc.onUpdate = onUpdate;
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
                .onDelete = acc.onDelete,
                .onUpdate = acc.onUpdate,
                .name = acc.name,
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

    /// Query 4: the indexes, as AllIndexes() reads them for one table, and from them the columns that are unique on their
    /// own.
    void LoadMssqlIndexes(SqlStatement& stmt, std::string_view schema, MssqlSchemaData& data)
    {
        auto const sql = std::format("SELECT t.object_id, {} {} {} ORDER BY t.object_id, i.name, ic.key_ordinal",
                                     MssqlIndexColumns,
                                     MssqlIndexSource,
                                     schema.empty() ? std::string {}
                                                    : std::format("AND SCHEMA_NAME(t.schema_id) = {}",
                                                                  SqlQueryFormatter::SqlServer().StringLiteral(schema)));
        auto cursor = stmt.ExecuteDirect(sql);

        // Index names are NOT unique across tables, so each table collects its own.
        auto collectors = std::map<int64_t, CatalogIndexCollector> {};
        while (cursor.FetchRow())
        {
            auto const objectId = static_cast<int64_t>(cursor.GetColumn<int>(1));
            collectors[objectId].Add(ReadIndexKeyColumn(cursor, 2, 7));
        }

        for (auto& [objectId, collector]: collectors)
        {
            auto const indexes = collector.Take();
            auto const primaryKeys = data.primaryKeysByObject.find(objectId);
            auto const uniqueColumns = UniqueColumnsOf(indexes);
            data.uniqueColumnsByObject[objectId] = std::set<std::string>(uniqueColumns.begin(), uniqueColumns.end());
            data.indexesByObject[objectId] = ReportedIndexes(
                indexes, primaryKeys != data.primaryKeysByObject.end() ? primaryKeys->second : std::vector<std::string> {});
        }
    }

    /// The keys of one table that mark its columns: what `detail::ReadOneTableLegacy` computes before it reads them.
    struct KeyContext
    {
        /// The primary-key columns.
        std::span<std::string const> primaryKeys;
        /// The columns that are unique on their own.
        std::span<std::string const> uniqueColumns;
        /// What the driver's column catalog does not tell, by column name.
        std::map<std::string, ColumnDetails> const& details;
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

    /// Corrects @p column by what the driver's column catalog does not tell.
    /// @param column The column to correct in place.
    /// @param details The details of the column.
    void ApplyColumnDetails(Column& column, ColumnDetails const& details)
    {
        using namespace SqlColumnTypeDefinitions;
        column.identity = details.identity;
        column.isAutoIncrement = details.identity.has_value() || details.countsWithOwnSequence;
        column.collation = details.collation;
        column.systemPeriod = details.systemPeriod;
        if (details.isGenerated)
            column.defaultValue = {}; // The expression, which only a computed column may have.
        if (auto const& type = details.correctedType)
        {
            column.type = *type;
            column.size = std::visit(
                [](auto const& described) -> std::size_t {
                    if constexpr (requires { described.size; })
                        return described.size;
                    else if constexpr (requires { described.precision; })
                        return described.precision;
                    else
                        return std::numeric_limits<std::int64_t>::digits10 + 1;
                },
                *type);
            auto const* const decimal = std::get_if<Decimal>(&*type);
            column.decimalDigits = static_cast<unsigned short>(decimal != nullptr ? decimal->scale : 0);
            return;
        }
        auto const isTemporal =
            std::holds_alternative<DateTime>(column.type) || std::holds_alternative<Timestamp>(column.type);
        auto const withTimeZone = column.dialectDependantTypeString == "timestamptz"sv;
        if (isTemporal && (withTimeZone || details.fractionDigits))
            column.type = Timestamp { .fractionDigits = details.fractionDigits, .withTimeZone = withTimeZone };
        if (!details.isUnlimited)
            return;
        // The driver reports a made-up size, which a table created from this description would enforce.
        if (std::holds_alternative<Decimal>(column.type))
        {
            column.type = Decimal { .precision = 0, .scale = 0 };
            column.size = 0;
            column.decimalDigits = 0;
        }
        else if (std::holds_alternative<Varchar>(column.type) || std::holds_alternative<NVarchar>(column.type)
                 || std::holds_alternative<Char>(column.type) || std::holds_alternative<NChar>(column.type))
        {
            column.type = UnlimitedText;
            column.size = UnlimitedText.size;
        }
    }

    /// Sets the properties of @p column that the table's keys give: primary key, unique, auto-increment, foreign key.
    /// @param column The column to mark in place.
    /// @param keys The table's keys.
    void ApplyKeyProperties(Column& column, KeyContext const& keys)
    {
        column.isPrimaryKey = std::ranges::contains(keys.primaryKeys, column.name);
        column.isUnique = std::ranges::contains(keys.uniqueColumns, column.name);
        if (auto const details = keys.details.find(column.name); details != keys.details.end())
            ApplyColumnDetails(column, details->second);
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
        // byte-identical we reproduce the same magic sizes for text/varchar(max)/image and, with
        // LobSizeUnicode above, for ntext/nvarchar(max). (sys.columns.max_length is just -1 for all of these, so the type
        // name plus the -1 sentinel is what selects the LOB form.)
        constexpr std::size_t LobSizeNonUnicode = 2147483647; // text, varchar(max), image, varbinary(max)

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
        std::optional<SqlColumnTypeDefinition> MssqlIdentifierOrTemporalType(std::string_view sysTypeName,
                                                                             int maxLength,
                                                                             int scale)
        {
            using namespace SqlColumnTypeDefinitions;
            if (sysTypeName == "uniqueidentifier")
                return Guid {};
            if (sysTypeName == "date")
                return Date {};
            if (sysTypeName == "time")
                return Time {};
            if (sysTypeName == "datetime" || sysTypeName == "smalldatetime")
                return DateTime {};
            if (sysTypeName == "datetime2" || sysTypeName == "datetimeoffset")
            {
                constexpr auto DefaultFractionDigits = 7;
                return Timestamp {
                    .fractionDigits =
                        scale == DefaultFractionDigits
                            ? std::nullopt
                            : std::optional { static_cast<std::uint8_t>(std::clamp(scale, 0, DefaultFractionDigits)) },
                    .withTimeZone = sysTypeName == "datetimeoffset",
                };
            }
            // rowversion is the modern alias for timestamp; both are 8-byte binary stamps.
            if (sysTypeName == "timestamp" || sysTypeName == "rowversion")
                return VarBinary { .size = MssqlByteSize(maxLength), .rowVersion = true };
            return std::nullopt;
        }

        /// The size @c SQLColumns reports for a column (its @c COLUMN_SIZE).
        /// @param sysTypeName The name of the system type.
        /// @param type What that is described as.
        /// @param metrics The size of the column in @c sys.columns.
        /// @return The size.
        std::size_t MssqlReportedSize(std::string_view sysTypeName,
                                      SqlColumnTypeDefinition const& type,
                                      MssqlColumnMetrics metrics)
        {
            constexpr auto GuidTextSize = std::size_t { 36 };
            if (sysTypeName == "xml")
                return 0; // unknown
            return std::visit(
                [&](auto const& described) -> std::size_t {
                    if constexpr (requires { described.size; })
                        return described.size;
                    else if constexpr (std::is_same_v<std::decay_t<decltype(described)>, SqlColumnTypeDefinitions::Guid>)
                        return GuidTextSize;
                    else
                        return static_cast<std::size_t>(std::max(metrics.precision, 0));
                },
                type);
        }
    } // namespace

    std::size_t CatalogColumnSize(int reportedSize, std::string_view dialectTypeName)
    {
        if (reportedSize <= 0 || std::ranges::contains(UnsizedTypeNames, dialectTypeName))
            return 0;
        return static_cast<std::size_t>(reportedSize);
    }

    namespace
    {
        /// The type a SQL Server system type is described as without losing anything.
        /// @param sysTypeName The name of the system type.
        /// @param metrics The size of the column.
        /// @return The type; nothing for a type that has no counterpart.
        std::optional<SqlColumnTypeDefinition> ExactMssqlType(std::string_view sysTypeName, MssqlColumnMetrics metrics)
        {
            if (auto type = MssqlIntegralType(sysTypeName))
                return type;
            if (auto type = MssqlNumericType(sysTypeName, metrics))
                return type;
            if (auto type = MssqlCharacterType(sysTypeName, metrics.maxLength))
                return type;
            if (auto type = MssqlBinaryType(sysTypeName, metrics.maxLength))
                return type;
            return MssqlIdentifierOrTemporalType(sysTypeName, metrics.maxLength, metrics.scale);
        }

        /// The sentence that tells that a column is described as computed no more.
        std::string DescribeComputedColumn(std::string_view column)
        {
            return std::format("the column \"{}\" is computed from others", column);
        }

        /// The sentence that tells that a column is described with another type.
        std::string DescribeReplacedType(std::string_view column, std::string_view typeName)
        {
            return std::format("the column \"{}\" has the type {}, which is described as text", column, typeName);
        }
    } // namespace

    SqlColumnTypeDefinition MakeColumnTypeFromMssqlSysType(std::string_view sysTypeName, MssqlColumnMetrics metrics)
    {
        if (auto type = ExactMssqlType(sysTypeName, metrics))
            return *type;
        // XML and JSON hold Unicode text of any length.
        if (sysTypeName == "xml" || sysTypeName == "json")
            return SqlColumnTypeDefinitions::NVarchar { .size = LobSizeUnicode };
        // Unknown / unmapped: fall back to a sized Varchar so callers still get a usable type.
        return SqlColumnTypeDefinitions::Varchar { .size = MssqlByteSize(metrics.maxLength) };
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
                auto const metrics = MssqlColumnMetrics {
                    .maxLength = columnRow.maxLength,
                    .precision = columnRow.precision,
                    .scale = columnRow.scale,
                };
                column.type = MakeColumnTypeFromMssqlSysType(columnRow.sysTypeName, metrics);
                column.size = MssqlReportedSize(columnRow.sysTypeName, column.type, metrics);
                column.decimalDigits = static_cast<unsigned short>(std::max(columnRow.scale, 0));
                column.collation = columnRow.collation;
                column.systemPeriod = columnRow.systemPeriod;
                if (!ExactMssqlType(columnRow.sysTypeName, metrics))
                    eventHandler.OnUndescribed(DescribeReplacedType(column.name, columnRow.sysTypeName));
                if (columnRow.isComputed)
                    eventHandler.OnUndescribed(DescribeComputedColumn(column.name));
                column.isNullable = columnRow.isNullable;
                column.defaultValue = columnRow.defaultValue;
                column.isPrimaryKey = std::ranges::contains(primaryKeys, column.name);
                column.isUnique = uniqueColumns.contains(column.name);
                column.isAutoIncrement = columnRow.identity.has_value();
                column.identity = columnRow.identity;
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

        auto const indexes = AllIndexes(stmt, fullyQualifiedTableName);
        auto const uniqueColumns = UniqueColumnsOf(indexes);
        auto const columnDetails = AllColumnDetails(stmt, fullyQualifiedTableName);
        for (auto const& [columnName, details]: columnDetails)
            if (details.isGenerated)
                eventHandler.OnUndescribed(DescribeComputedColumn(columnName));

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

            eventHandler.OnIndexes(ReportedIndexes(indexes, primaryKeys));
        }

        auto const keys = KeyContext {
            .primaryKeys = primaryKeys,
            .uniqueColumns = uniqueColumns,
            .details = columnDetails,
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
            auto const cType = ColumnTypeDefinitionOf(
                Driver::CatalogColumnType(columnStmt.DriverHandle(), type), column.size, column.decimalDigits);
            if (cType.has_value())
                column.type = *cType;
            else if (serverType != SqlServerType::MICROSOFT_SQL)
            {
                SqlLogger::GetLogger().OnError(SqlError::UNSUPPORTED_TYPE);
                throw std::runtime_error(std::format("Unsupported data type: {}", type));
            }

            if (serverType == SqlServerType::MICROSOFT_SQL
                && IsMssqlLegacyLobColumn(Driver::CatalogColumnType(columnStmt.DriverHandle(), type),
                                          column.dialectDependantTypeString))
                MarkAsLegacyLob(column.type);

            // SQL Server's own types, which ODBC has no code for or describes as a plain DATETIME.
            constexpr auto MssqlOwnTypes = std::array { "datetime2"sv, "datetimeoffset"sv };
            if (serverType == SqlServerType::MICROSOFT_SQL
                && (!cType || std::ranges::contains(MssqlOwnTypes, std::string_view { column.dialectDependantTypeString })))
                column.type = MakeColumnTypeFromMssqlSysType(
                    column.dialectDependantTypeString,
                    { .maxLength = -1, .precision = static_cast<int>(column.size), .scale = column.decimalDigits });

            // MS SQL Server reports a float's precision in COLUMN_SIZE, not in DECIMAL_DIGITS.
            if (serverType == SqlServerType::MICROSOFT_SQL
                && std::holds_alternative<SqlColumnTypeDefinitions::Real>(column.type))
            {
                column.type = SqlColumnTypeDefinitions::Real { .precision = MssqlFloatPrecision(column.size) };
            }
            else
                ApplyTypeNameFixups(column);

            ApplyKeyProperties(column, keys);
            if (serverType == SqlServerType::MICROSOFT_SQL)
            {
                // By the base type: SQLColumns names a type of the user, or sysname, by its own name.
                auto const details = columnDetails.find(column.name);
                auto const typeName = details != columnDetails.end()
                                          ? std::string_view { details->second.declaredType }
                                          : std::string_view { column.dialectDependantTypeString };
                if (!ExactMssqlType(typeName, {}))
                    eventHandler.OnUndescribed(DescribeReplacedType(column.name, typeName));
                if (typeName == "timestamp"sv)
                    if (auto* const rowVersion = std::get_if<SqlColumnTypeDefinitions::VarBinary>(&column.type))
                        rowVersion->rowVersion = true;
            }
            if (serverType == SqlServerType::POSTGRESQL
                && !std::ranges::contains(DescribedPostgreSqlTypes, std::string_view { column.dialectDependantTypeString }))
                eventHandler.OnUndescribed(DescribeReplacedType(column.name, column.dialectDependantTypeString));

            eventHandler.OnColumn(column);
        }

        eventHandler.OnTableEnd();
    }

    /// The virtual tables of a schema, and the tables these keep their data in.
    /// @param stmt The statement whose connection reads them (on a statement of its own).
    /// @param schema The schema, or empty.
    /// @return The names, each with whether it is a virtual table; empty when the library is too old to tell.
    [[nodiscard]] static std::map<std::string, bool> VirtualTables(SqlStatement& stmt, std::string_view schema)
    {
        auto tables = std::map<std::string, bool> {};
        auto const query = stmt.Connection().QueryFormatter().VirtualTablesQuery(schema);
        if (query.empty())
            return tables;
        try
        {
            auto tablesStmt = SqlStatement { stmt.Connection() };
            auto cursor = tablesStmt.ExecuteDirect(query);
            while (cursor.FetchRow())
            {
                auto name = GetTextColumn(cursor, 1);
                tables.emplace(std::move(name), cursor.GetColumn<int>(2) != 0);
            }
        }
        catch (SqlException const&)
        {
            // SQLite has the pragma since version 3.37.
            tables.clear();
        }
        return tables;
    }

    void ReadAllTablesLegacy(SqlStatement& stmt,
                             std::string_view database,
                             std::string_view schema,
                             EventHandler& eventHandler)
    {
        ZoneScopedN("SqlSchema::ReadAllTablesLegacy");
        if (!schema.empty())
            ZoneTextObject(schema);

        auto tablesWithSchema = AllTables(stmt, database, schema);
        auto const escape = SearchPatternEscape(stmt);
        auto const virtualTables = VirtualTables(stmt, schema);
        std::erase_if(tablesWithSchema, [&](TableWithSchema const& table) {
            auto const it = virtualTables.find(table.name);
            return it != virtualTables.end() && !it->second;
        });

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
            if (virtualTables.contains(tableName))
                eventHandler.OnVirtualTable();

            ReadOneTableLegacy(stmt, database, tableSchema, tableName, escape, eventHandler, TableReadScope::Full);
        }
    }

    /// Restores the catalog's own spelling of the table names a foreign key references.
    ///
    /// At least the SQLite driver reports referenced table names in lower case, so a constraint read
    /// back names a table that does not exist under that spelling. Both @ref ReadAllTables and
    /// @ref ReadTable route through here so the two cannot drift apart.
    ///
    /// @param foreignKeys Constraints to rewrite in place.
    /// @param tableNames The names of all tables, as the catalog spells them.
    /// @param tableNameCaseMap Lower-cased table name to the catalog's spelling.
    void ApplyForeignKeyTableNameCasing(std::vector<ForeignKeyConstraint>& foreignKeys,
                                        std::set<std::string> const& tableNames,
                                        std::map<std::string, std::string> const& tableNameCaseMap)
    {
        auto const exists = [&](std::string const& tableName) {
            return tableNames.contains(tableName);
        };
        auto const restore = [&](std::string& tableName) {
            // Two tables whose names differ only in case are two tables: a name that exists is right as it is.
            if (exists(tableName))
                return;
            if (auto const entry = tableNameCaseMap.find(Lightweight::detail::ToAsciiLower(tableName));
                entry != tableNameCaseMap.end())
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
            auto const requestedName = Lightweight::detail::ToAsciiLower(table.table);
            auto const pick = [&](std::vector<TableWithSchema> const& candidates,
                                  TableResolutionStep step) -> std::optional<ResolvedTable> {
                // The table of exactly this name, where another one differs from it in case only.
                auto entry = std::ranges::find(candidates, table.table, &TableWithSchema::name);
                if (entry == candidates.end())
                    entry = std::ranges::find_if(candidates, [&](TableWithSchema const& candidate) {
                        return Lightweight::detail::ToAsciiLower(candidate.name) == requestedName;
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
        auto const lowerCaseSchema = Lightweight::detail::ToAsciiLower(schema);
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
        // (schema, name as the key spells it) -> the catalog's spelling, or nullopt if the catalog has none.
        using SpellingKey = std::pair<std::string, std::string>;
        auto spellings = std::map<SpellingKey, std::optional<std::string>> {};
        for (auto const& schema: { std::string(requestedSchema), table.schema })
            spellings[SpellingKey { schema, table.name }] = table.name;

        auto const restore = [&](FullyQualifiedTableName& reference) {
            auto schema = reference.schema.empty() ? std::string(requestedSchema) : reference.schema;
            auto const [entry, inserted] = spellings.try_emplace(SpellingKey { schema, reference.table });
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
        std::set<std::string> allTableNames {};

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
                tableNameCaseMap[Lightweight::detail::ToAsciiLower(name)] = name;
            allTableNames.insert(tableNames.begin(), tableNames.end());
        }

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

        void OnUndescribed(std::string const& description) override
        {
            tables.back().undescribed.push_back(description);
        }

        void OnVirtualTable() override
        {
            tables.back().isVirtual = true;
        }
    } eventHandler { tables, tableNameCaseMap, std::move(callback), std::move(tableReadyCallback), std::move(tableFilter),
                     schema };
    ReadAllTables(stmt, database, schema, eventHandler);

    // Fixup table names in foreign keys
    // (Because at least Sqlite returns them in lowercase)
    for (auto& table: tables)
    {
        detail::ApplyForeignKeyTableNameCasing(table.foreignKeys, eventHandler.allTableNames, tableNameCaseMap);
        detail::ApplyForeignKeyTableNameCasing(table.externalForeignKeys, eventHandler.allTableNames, tableNameCaseMap);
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
        void OnUndescribed(std::string const& description) override
        {
            table.undescribed.push_back(description);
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

namespace
{
    /// @param key A foreign key of a table.
    /// @param columns The columns of the plan for that table.
    /// @return Whether one of them declares the key.
    bool IsDeclaredAtColumn(ForeignKeyConstraint const& key, std::vector<SqlColumnDeclaration> const& columns)
    {
        return key.foreignKey.columns.size() == 1 && std::ranges::any_of(columns, [&](SqlColumnDeclaration const& column) {
                   return column.name == key.foreignKey.columns.front() && column.foreignKey
                          && column.foreignKey->tableName == key.primaryKey.table.table
                          && column.foreignKey->schemaName == key.primaryKey.table.schema
                          && std::ranges::equal(key.primaryKey.columns, std::array { column.foreignKey->columnName });
               });
    }

    /// @param column A column of a table.
    /// @return What the column refers to; nothing if it does not, or only together with other columns.
    std::optional<SqlForeignKeyReferenceDefinition> SingleColumnReference(Column const& column)
    {
        if (!column.foreignKeyConstraint)
            return std::nullopt;

        auto const& key = *column.foreignKeyConstraint;
        if (key.foreignKey.columns.size() != 1 || key.primaryKey.columns.size() != 1)
            return std::nullopt;

        return SqlForeignKeyReferenceDefinition {
            .tableName = key.primaryKey.table.table,
            .columnName = key.primaryKey.columns.front(),
            .onDelete = key.onDelete,
            .onUpdate = key.onUpdate,
            .schemaName = key.primaryKey.table.schema,
        };
    }
} // namespace

SqlCreateTablePlan MakeCreateTablePlan(Table const& tableDescription)
{
    auto plan = SqlCreateTablePlan {};

    plan.schemaName = tableDescription.schema;
    plan.tableName = tableDescription.name;

    for (auto const& columnDescription: tableDescription.columns)
    {
        auto columnDecl = SqlColumnDeclaration {
            .name = columnDescription.name,
            .type = columnDescription.type,
            .primaryKey =
                [&] {
                    if (columnDescription.isPrimaryKey)
                        return columnDescription.isAutoIncrement ? SqlPrimaryKeyType::AUTO_INCREMENT
                                                                 : SqlPrimaryKeyType::MANUAL;

                    return SqlPrimaryKeyType::NONE;
                }(),
            .foreignKey = SingleColumnReference(columnDescription),
            .required = !columnDescription.isNullable,
            .unique = columnDescription.isUnique,
            // The default of a column that counts itself up draws from a sequence that the new table brings itself.
            .defaultValue = columnDescription.isAutoIncrement ? std::string {} : columnDescription.defaultValue,
            .index = false,
            .primaryKeyIndex = [&]() -> uint16_t {
                auto const it = std::ranges::find(tableDescription.primaryKeys, columnDescription.name);
                if (it != tableDescription.primaryKeys.end())
                    return static_cast<uint16_t>(std::distance(tableDescription.primaryKeys.begin(), it) + 1);
                return 0;
            }(),
            .identity = columnDescription.isAutoIncrement && !columnDescription.isPrimaryKey && !columnDescription.identity
                            ? std::optional { SqlIdentityDefinition {} } // a sequence of the column's own
                            : columnDescription.identity,
            .collation = columnDescription.collation,
        };

        plan.columns.emplace_back(std::move(columnDecl));
    }

    for (auto const& fk: tableDescription.foreignKeys)
    {
        // A key of one column is declared at its column above; listing it here too would create it twice.
        if (IsDeclaredAtColumn(fk, plan.columns))
            continue;
        plan.foreignKeys.emplace_back(SqlCompositeForeignKeyConstraint {
            .columns = fk.foreignKey.columns,
            .referencedTableName = fk.primaryKey.table.table,
            .referencedColumns = fk.primaryKey.columns,
            .onDelete = fk.onDelete,
            .onUpdate = fk.onUpdate,
            .constraintName = {},
            .referencedSchemaName = fk.primaryKey.table.schema,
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
