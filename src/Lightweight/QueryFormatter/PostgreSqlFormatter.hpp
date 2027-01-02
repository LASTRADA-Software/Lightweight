// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../SqlQueryFormatter.hpp"
#include "SQLiteFormatter.hpp"

#include <reflection-cpp/reflection.hpp>

#include <algorithm>
#include <format>
#include <string>
#include <string_view>

namespace Lightweight
{

class PostgreSqlFormatter final: public SQLiteQueryFormatter
{
  protected:
    [[nodiscard]] bool StoresTemporalValuesAsText() const noexcept override
    {
        return false;
    }

  public:
    using SQLiteQueryFormatter::CreateTable;

    [[nodiscard]] bool RequiresTableRebuildForSchemaChange() const noexcept override
    {
        return false;
    }

    [[nodiscard]] bool IdentifiersAreCaseInsensitive() const noexcept override
    {
        return false;
    }

    [[nodiscard]] bool HasNativeGuidType() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool ComparesFixedCharWithPadSemantics() const noexcept override
    {
        return true;
    }

    /// PostgreSQL enforces its column types: undoes the SQLite formatter's answer.
    [[nodiscard]] bool ReportsUnconvertibleCellsAsNull() const noexcept override
    {
        return false;
    }

    /// psqlODBC reports a boolean true as -1 under the connection option TrueIsMinus1=1.
    [[nodiscard]] bool BooleanTrueMayBeMinusOne() const noexcept override
    {
        return true;
    }

    /// The PostgreSQL driver converts every integer C type over its range: undoes the SQLite formatter's answer.
    [[nodiscard]] bool ConvertsNarrowIntegerCTypes() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool BoundsBulkLoadTransactionSize() const noexcept override
    {
        return false;
    }

    [[nodiscard]] std::string FoldUnquotedIdentifier(std::string_view identifier) const override
    {
        auto folded = std::string(identifier);
        std::ranges::transform(
            folded, folded.begin(), [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; });
        return folded;
    }

    [[nodiscard]] bool SupportsSchemas() const noexcept override
    {
        return true;
    }

    [[nodiscard]] std::string_view DefaultSchemaName() const noexcept override
    {
        return "public";
    }

    [[nodiscard]] bool DropTableKeepsReferences() const noexcept override
    {
        return false;
    }

    [[nodiscard]] std::string SchemaExistsQuery(std::string_view schema) const override
    {
        return std::format("SELECT COUNT(*) FROM pg_namespace WHERE nspname = {}", StringLiteral(schema));
    }

    [[nodiscard]] std::string VirtualTablesQuery(std::string_view /*schema*/) const override
    {
        return {};
    }

    [[nodiscard]] bool KeepsNotANumber() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool IsSameColumnType(std::string_view created,
                                        SqlColumnTypeDefinition const& existing,
                                        std::string_view dialectTypeName) const override
    {
        // The override in between is about the types of SQLite.
        return IsSpelledLike(created, existing, dialectTypeName);
    }

    [[nodiscard]] bool DropColumnDropsPrimaryKey() const noexcept override
    {
        return true;
    }

    /// PostgreSQL has no bracket quoting: undoes the SQLite formatter's answer.
    [[nodiscard]] BracketIdentifiers BracketIdentifierQuoting() const noexcept override
    {
        return BracketIdentifiers::None;
    }

    [[nodiscard]] std::string CreateSchemaIfNotExists(std::string_view schema) const override
    {
        // CREATE SCHEMA IF NOT EXISTS checks the CREATE privilege on the database even when the schema exists.
        // The dollar-quote tag must not occur in the name, or the name would end the DO body.
        auto tag = std::string { "$lw$" };
        auto tagNumber = 0;
        while (schema.contains(tag))
            tag = std::format("$lw{}$", ++tagNumber);
        return std::format(R"(DO {0} BEGIN IF NOT EXISTS (SELECT 1 FROM pg_namespace WHERE nspname = {1}) THEN )"
                           R"(CREATE SCHEMA "{2}"; END IF; END {0})",
                           tag,
                           StringLiteral(schema),
                           DoubleQuoteCharacter(schema, '"'));
    }

    /// A plain `'...'` literal, or for a value holding a backslash an escape string literal, `E'...'` with
    /// backslashes and quotes doubled: in a plain literal a backslash escapes the character after it when the
    /// session has `standard_conforming_strings` off, while an escape string literal reads the same under
    /// either setting.
    [[nodiscard]] std::string StringLiteral(std::string_view value) const noexcept override
    {
        if (!value.contains('\\'))
            return SQLiteQueryFormatter::StringLiteral(value);
        return std::format("E'{}'", DoubleQuoteCharacter(DoubleQuoteCharacter(value, '\\'), '\''));
    }

    /// A one-character literal, escaped as StringLiteral(std::string_view) does.
    [[nodiscard]] std::string StringLiteral(char value) const noexcept override
    {
        return StringLiteral(std::string_view { &value, 1 });
    }

    [[nodiscard]] StringList DropTable(std::string_view schemaName,
                                       std::string_view const& tableName,
                                       bool ifExists = false,
                                       bool cascade = false) const override
    {
        std::string sql = ifExists ? std::format("DROP TABLE IF EXISTS {}", FormatTableName(schemaName, tableName))
                                   : std::format("DROP TABLE {}", FormatTableName(schemaName, tableName));
        if (cascade)
            sql += " CASCADE";
        sql += ";";
        return { sql };
    }

    [[nodiscard]] std::string BinaryLiteral(std::span<uint8_t const> data) const override
    {
        std::string result;
        result.reserve((data.size() * 2) + 6);
        // An escape string literal, for the reason StringLiteral() gives.
        result += "E'\\\\x";
        for (uint8_t byte: data)
            result += std::format("{:02X}", byte);
        result += "'";
        return result;
    }

    /// A plain string literal, as the catalog reports it: ColumnDefaultProblem() accepts no escape string literal. It
    /// relies on @c standard_conforming_strings, which RestoreSessionStatements() turns on.
    [[nodiscard]] std::string BinaryDefaultLiteral(std::span<uint8_t const> data) const override
    {
        auto literal = std::string { "'\\x" };
        literal.reserve((data.size() * 2) + 4);
        for (auto const byte: data)
            literal += std::format("{:02X}", byte);
        literal += '\'';
        return literal;
    }

    [[nodiscard]] std::string QueryLastInsertId(std::string_view tableName) const override
    {
        // Both functions answer for this session only, so other clients do not matter. lastval() is the last
        // value of any sequence, though, which a trigger may have moved on; currval() asks the table's own.
        if (tableName.empty())
            return "SELECT lastval();";
        auto const table = StringLiteral(QuoteTableReference(tableName));
        return std::format(
            "SELECT COALESCE((SELECT currval(pg_get_serial_sequence({0}, attname::text)) FROM pg_attribute "
            "WHERE attrelid = to_regclass({0}) AND attnum > 0 AND NOT attisdropped "
            "AND pg_get_serial_sequence({0}, attname::text) IS NOT NULL ORDER BY attnum LIMIT 1), lastval());",
            table);
    }

    /// @copydoc SqlQueryFormatter::InsertReturningKey
    [[nodiscard]] std::string InsertReturningKey(std::string_view insertStatement, std::string_view keyColumn) const override
    {
        return std::format("{} RETURNING {}", insertStatement, QuoteIdentifier(keyColumn));
    }

    [[nodiscard]] std::string_view DateFunction() const noexcept override
    {
        return "CURRENT_DATE";
    }

    [[nodiscard]] std::string_view AbortedTransactionProbe() const noexcept override
    {
        return "SELECT 1";
    }

    [[nodiscard]] bool IsAbortedTransactionError(SqlErrorInfo const& error) const noexcept override
    {
        return error.sqlState == "25P02"; // in_failed_sql_transaction
    }

    /// PostgreSQL session default schema is selected via `search_path`. We
    /// pin the migration tool's chosen schema first and fall back to `public`
    /// so unqualified references to built-ins keep resolving. Schema names
    /// must be pre-validated by the caller (see
    /// `MigrationManager::SetDefaultSchema`).
    [[nodiscard]] std::string SetDefaultSchemaStatement(std::string_view schema) const override
    {
        if (schema.empty())
            return {};
        return std::format("SET search_path TO {}, public", QuoteIdentifier(schema));
    }

    [[nodiscard]] std::string BuildColumnDefinition(SqlColumnDeclaration const& column) const override
    {
        std::stringstream sqlQueryString;

        sqlQueryString << QuoteIdentifier(column.name) << ' ';

        // A default of nextval() is one like any other: its sequence may be shared with other tables.
        bool const isAutoIncrement = column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT;

        if (column.identity)
            sqlQueryString << std::format("{} GENERATED {} AS IDENTITY (START WITH {} INCREMENT BY {})",
                                          IdentityColumnType(column.type),
                                          column.identity->generatedAlways ? "ALWAYS" : "BY DEFAULT",
                                          column.identity->start,
                                          column.identity->increment);
        else if (isAutoIncrement)
            sqlQueryString << SerialColumnType(column.type);
        else
            sqlQueryString << ColumnType(column.type);

        if (column.required)
            sqlQueryString << " NOT NULL";

        if (isAutoIncrement)
            sqlQueryString << " PRIMARY KEY";
        else if (column.primaryKey == SqlPrimaryKeyType::NONE && !column.index && column.unique)
            sqlQueryString << " UNIQUE";

        // Don't output default value for auto-increment columns as SERIAL handles it
        if (!column.defaultValue.empty() && !isAutoIncrement && !column.identity)
            sqlQueryString << " DEFAULT " << ParenthesizedDefault(column.defaultValue);

        return sqlQueryString.str();
    }

    /// The type of an identity column, which PostgreSQL allows for its integer types only.
    /// @param type The declared column type.
    /// @return The type; `BIGINT` for one that is no integer (such as SQL Server's `DECIMAL(18, 0) IDENTITY`).
    [[nodiscard]] std::string IdentityColumnType(SqlColumnTypeDefinition const& type) const
    {
        using namespace SqlColumnTypeDefinitions;
        auto const isInteger = std::holds_alternative<Integer>(type) || std::holds_alternative<Bigint>(type)
                               || std::holds_alternative<Smallint>(type) || std::holds_alternative<Tinyint>(type);
        return isInteger ? ColumnType(type) : "BIGINT";
    }

    /// Undoes the SQLite formatter's answer.
    [[nodiscard]] bool SupportsIdentityColumns() const noexcept override
    {
        return true;
    }

    /// Reads the sequence of the column, where the user may.
    [[nodiscard]] std::string LastIdentityValueQuery(std::string_view schema,
                                                     std::string_view table,
                                                     std::string_view column) const override
    {
        return std::format("SELECT CASE WHEN has_sequence_privilege(s.id, 'SELECT,USAGE') "
                           "THEN pg_sequence_last_value(s.id) END "
                           "FROM (SELECT pg_get_serial_sequence({}, {})::regclass AS id) AS s",
                           StringLiteral(FormatTableName(schema, table)),
                           StringLiteral(column));
    }

    /// Moves the sequence of a column that counts itself up past the loaded values, and makes the database refuse given
    /// values again where the column was declared so.
    [[nodiscard]] StringList FinishLoadingIdentityColumn(std::string_view schema,
                                                         std::string_view table,
                                                         SqlColumnDeclaration const& column,
                                                         std::optional<std::int64_t> lastValue) const override
    {
        auto const counts = column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT || column.identity.has_value();
        if (!counts)
            return {};
        auto const identity = column.identity.value_or(SqlIdentityDefinition {});
        auto const qualifiedTable = FormatTableName(schema, table);
        auto const countsUp = identity.increment >= 0;
        // GREATEST and LEAST ignore the NULL of an empty table.
        auto const largest = lastValue ? std::format("{}({}({}), {})",
                                                     countsUp ? "GREATEST" : "LEAST",
                                                     countsUp ? "MAX" : "MIN",
                                                     QuoteIdentifier(column.name),
                                                     *lastValue)
                                       : std::format("{}({})", countsUp ? "MAX" : "MIN", QuoteIdentifier(column.name));
        // No row, so no call, when no value was given or every value lies before the first one the sequence gives.
        auto statements =
            StringList { std::format("SELECT setval(pg_get_serial_sequence({}, {}), {}) FROM {} HAVING {} {} {}",
                                     StringLiteral(qualifiedTable),
                                     StringLiteral(column.name),
                                     largest,
                                     qualifiedTable,
                                     largest,
                                     countsUp ? ">=" : "<=",
                                     identity.start) };
        if (identity.generatedAlways)
            statements.emplace_back(std::format(
                "ALTER TABLE {} ALTER COLUMN {} SET GENERATED ALWAYS", qualifiedTable, QuoteIdentifier(column.name)));
        return statements;
    }

    /// Maps a declared integer column type onto the matching PostgreSQL auto-increment pseudo-type.
    ///
    /// PostgreSQL picks the underlying integer width from the serial spelling, so the width must
    /// follow the declared type. Emitting a plain `SERIAL` for a `Bigint` key would silently create
    /// a 32-bit `integer` column that caps at 2^31-1 and no longer matches `BIGINT` foreign keys
    /// referencing it.
    ///
    /// @note `Smallint` and `Tinyint` map onto `SMALLSERIAL`, whose underlying `smallint` caps at
    ///       32767 — declaring a narrow auto-increment key buys a correspondingly narrow key space.
    /// @note A declared type with no integer equivalent at all (`Guid`, `Varchar`, `Decimal`, ...)
    ///       falls through to `SERIAL`, i.e. it is silently coerced to a 32-bit integer column.
    ///       PostgreSQL accepts that DDL, so the mismatch only surfaces later when reading the
    ///       column back into the declared C++ type. Auto-increment is only meaningful on an
    ///       integer key; prefer rejecting such records at the call site.
    ///
    /// @param type The declared column type.
    /// @return The serial pseudo-type to emit; `SERIAL` for any type without a narrower or wider
    ///         serial equivalent.
    [[nodiscard]] static std::string_view SerialColumnType(SqlColumnTypeDefinition const& type)
    {
        using namespace SqlColumnTypeDefinitions;

        return std::visit(detail::overloaded {
                              [](Bigint const&) -> std::string_view { return "BIGSERIAL"; },
                              [](Smallint const&) -> std::string_view { return "SMALLSERIAL"; },
                              // NB: PostgreSQL has no 1-byte integer type, so the narrowest
                              // available serial is used here, matching ColumnType(Tinyint).
                              [](Tinyint const&) -> std::string_view { return "SMALLSERIAL"; },
                              [](auto const&) -> std::string_view { return "SERIAL"; },
                          },
                          type);
    }

    /// The widest `VARCHAR(n)` PostgreSQL accepts. A wider column, such as a SQL Server `VARCHAR(MAX)` or `TEXT`
    /// column read from an archive, can only be `TEXT` here.
    static constexpr std::size_t MaxVarcharLength = 10'485'760;

    /// `SERIAL` and identity columns have an integer type, whatever type is declared.
    [[nodiscard]] std::string CreatedColumnType(SqlColumnDeclaration const& column) const override
    {
        using namespace SqlColumnTypeDefinitions;
        if (column.identity)
            return IdentityColumnType(column.type);
        if (column.primaryKey != SqlPrimaryKeyType::AUTO_INCREMENT)
            return ColumnType(column.type);
        // The types behind SerialColumnType().
        auto const hasSerialOfItsOwn = std::holds_alternative<Bigint>(column.type)
                                       || std::holds_alternative<Smallint>(column.type)
                                       || std::holds_alternative<Tinyint>(column.type);
        return hasSerialOfItsOwn ? ColumnType(column.type) : ColumnType(Integer {});
    }

    /// Undoes the SQLite formatter's answer.
    [[nodiscard]] std::string ExistingColumnType(SqlColumnTypeDefinition const& type,
                                                 std::string_view /*dialectTypeName*/) const override
    {
        return ColumnType(type);
    }

    [[nodiscard]] std::string ColumnType(SqlColumnTypeDefinition const& type) const override
    {
        using namespace SqlColumnTypeDefinitions;

        // PostgreSQL stores all strings as UTF-8
        return std::visit(detail::overloaded {
                              [](Bigint const&) -> std::string { return "BIGINT"; },
                              [](Binary const& type) -> std::string { return std::format("BYTEA", type.size); },
                              [](Bool const&) -> std::string { return "BOOLEAN"; },
                              [](Char const& type) -> std::string { return std::format("CHAR({})", type.size); },
                              [](Date const&) -> std::string { return "DATE"; },
                              [](DateTime const&) -> std::string { return "TIMESTAMP"; },
                              [](Decimal const& type) -> std::string {
                                  if (type.precision == 0)
                                      return "NUMERIC";
                                  return std::format("DECIMAL({}, {})", type.precision, type.scale);
                              },
                              [](Guid const&) -> std::string { return "UUID"; },
                              [](Integer const&) -> std::string { return "INTEGER"; },
                              [](NChar const& type) -> std::string { return std::format("CHAR({})", type.size); },
                              [](NVarchar const& type) -> std::string {
                                  if (type.size == 0 || type.size > MaxVarcharLength)
                                      return "TEXT";
                                  return std::format("VARCHAR({})", type.size);
                              },
                              [](Real const& type) -> std::string {
                                  // PostgreSQL REAL is float4; a Real with precision > 24 (e.g. an
                                  // introspected double-precision/float(53) column) must round-trip
                                  // as DOUBLE PRECISION or restore silently narrows it to float32.
                                  return type.precision > 24 ? "DOUBLE PRECISION" : "REAL";
                              },
                              [](Smallint const&) -> std::string { return "SMALLINT"; },
                              [](Text const&) -> std::string { return "TEXT"; },
                              [](Time const&) -> std::string { return "TIME"; },
                              [](Timestamp const& type) -> std::string {
                                  // Microseconds are the most PostgreSQL keeps, and what it keeps by default.
                                  constexpr auto MaxFractionDigits = 6;
                                  auto const digits = type.fractionDigits && *type.fractionDigits < MaxFractionDigits
                                                          ? std::format("({})", *type.fractionDigits)
                                                          : std::string {};
                                  return std::format("TIMESTAMP{}{}", digits, type.withTimeZone ? " WITH TIME ZONE" : "");
                              },
                              // NB: PostgreSQL doesn't have a TINYINT type, but it does have a SMALLINT type.
                              [](Tinyint const&) -> std::string { return "SMALLINT"; },
                              [](VarBinary const& /*type*/) -> std::string { return std::format("BYTEA"); },
                              [](Varchar const& type) -> std::string {
                                  if (type.size == 0 || type.size > MaxVarcharLength)
                                      return "TEXT";
                                  return std::format("VARCHAR({})", type.size);
                              },
                          },
                          type);
    }

    /// @brief The name of an existing index as `DROP INDEX` takes it: in the schema of its table.
    /// @param schemaName The schema of the table; empty for the search path.
    /// @param indexName The index.
    /// @return The quoted name.
    [[nodiscard]] static std::string QuoteIndex(std::string_view schemaName, std::string_view indexName)
    {
        return FormatTableName(schemaName, indexName);
    }

    [[nodiscard]] std::string IndexColumnsQuery(std::string_view schema, std::string_view table) const override
    {
        return std::format("SELECT c.relname, a.attname FROM pg_index AS i JOIN pg_class AS c ON c.oid = i.indexrelid "
                           "CROSS JOIN LATERAL unnest(i.indkey::int2[]) WITH ORDINALITY AS k(attnum, position) "
                           "LEFT JOIN pg_attribute AS a ON a.attrelid = i.indrelid AND a.attnum = k.attnum "
                           "WHERE i.indrelid = to_regclass({}) AND k.position <= i.indnkeyatts AND NOT EXISTS "
                           "(SELECT 1 FROM pg_constraint AS x WHERE x.conindid = i.indexrelid AND x.contype <> 'f') "
                           "ORDER BY c.relname, k.position",
                           StringLiteral(FormatTableName(schema, table)));
    }

    [[nodiscard]] std::string IndexDefinitionsQuery(std::string_view schema, std::string_view table) const override
    {
        return std::format(
            "SELECT c.relname, CASE WHEN i.indisunique THEN 1 ELSE 0 END, a.attname, "
            "(i.indoption::int2[])[k.position - 1] & 1, CASE WHEN i.indpred IS NULL THEN 0 ELSE 1 END, "
            "concat_ws(' and ', CASE WHEN m.amname <> 'btree' THEN 'is a ' || m.amname || ' index' END, "
            "CASE WHEN i.indnkeyatts < i.indnatts THEN 'has INCLUDE columns' END, "
            // NULLs come last in an ascending and first in a descending order.
            "CASE WHEN m.amname = 'btree' AND EXISTS (SELECT 1 FROM unnest(i.indoption::int2[]) AS o "
            "WHERE o IN (1, 2)) THEN 'puts its NULLs elsewhere (NULLS FIRST or LAST)' END, "
            "CASE WHEN EXISTS (SELECT 1 FROM unnest(i.indclass::oid[]) AS s JOIN pg_opclass AS p "
            "ON p.oid = s WHERE NOT p.opcdefault) THEN 'has an operator class' END) "
            "FROM pg_index AS i JOIN pg_class AS c ON c.oid = i.indexrelid JOIN pg_am AS m ON m.oid = c.relam "
            "CROSS JOIN LATERAL unnest(i.indkey::int2[]) WITH ORDINALITY AS k(attnum, position) "
            "LEFT JOIN pg_attribute AS a ON a.attrelid = i.indrelid AND a.attnum = k.attnum "
            "WHERE i.indrelid = to_regclass({}) AND k.position <= i.indnkeyatts "
            "ORDER BY c.relname, k.position",
            StringLiteral(FormatTableName(schema, table)));
    }

    /// `attgenerated` is read through JSON, as PostgreSQL has it since version 12 only.
    [[nodiscard]] std::string ColumnDetailsQuery(std::string_view schema, std::string_view table) const override
    {
        return std::format("SELECT a.attname, CASE WHEN COALESCE(to_jsonb(a)->>'attgenerated', '') <> '' THEN 1 ELSE 0 END, "
                           "CASE a.attidentity WHEN 'a' THEN 2 WHEN 'd' THEN 1 ELSE 0 END, s.seqstart, s.seqincrement, "
                           "CASE WHEN a.atttypmod = -1 AND t.typlen = -1 THEN 1 ELSE 0 END, "
                           "CASE WHEN a.atttypmod >= 0 AND t.typname IN ('timestamp', 'timestamptz') THEN a.atttypmod END, "
                           "format_type(a.atttypid, a.atttypmod), "
                           "CASE WHEN pg_get_expr(d.adbin, d.adrelid) LIKE 'nextval(%' AND EXISTS ("
                           "SELECT 1 FROM pg_depend AS o WHERE o.classid = 'pg_attrdef'::regclass AND o.objid = d.oid "
                           "AND o.refclassid = 'pg_class'::regclass "
                           "AND o.refobjid = to_regclass(pg_get_serial_sequence({0}, a.attname::text))) THEN 1 ELSE 0 END "
                           "FROM pg_attribute AS a JOIN pg_type AS t ON t.oid = a.atttypid "
                           "LEFT JOIN pg_attrdef AS d ON d.adrelid = a.attrelid AND d.adnum = a.attnum "
                           "LEFT JOIN pg_sequence AS s ON a.attidentity <> '' "
                           "AND s.seqrelid = to_regclass(pg_get_serial_sequence({0}, a.attname::text)) "
                           "WHERE a.attrelid = to_regclass({0}) AND a.attnum > 0 AND NOT a.attisdropped ORDER BY a.attnum",
                           StringLiteral(FormatTableName(schema, table)));
    }

    /// `DROP TABLE ... CASCADE` drops the views on the table and the views on those.
    [[nodiscard]] std::string DependentViewsQuery(std::string_view schema, std::string_view table) const override
    {
        return std::format("WITH RECURSIVE dependent(oid) AS (SELECT to_regclass({})::oid UNION "
                           "SELECT r.ev_class FROM dependent AS p JOIN pg_depend AS d ON d.refobjid = p.oid "
                           "AND d.refclassid = 'pg_class'::regclass AND d.classid = 'pg_rewrite'::regclass "
                           "JOIN pg_rewrite AS r ON r.oid = d.objid) "
                           "SELECT n.nspname || '.' || c.relname FROM dependent AS v JOIN pg_class AS c ON c.oid = v.oid "
                           "JOIN pg_namespace AS n ON n.oid = c.relnamespace WHERE c.relkind IN ('v', 'm') ORDER BY 1",
                           StringLiteral(FormatTableName(schema, table)));
    }

    /// A time with a time zone, which the driver would convert to the time zone of the session and report without it.
    [[nodiscard]] std::string LosslessColumnExpression(SqlColumnTypeDefinition const& type,
                                                       std::string_view quotedColumn) const override
    {
        auto const* const timestamp = std::get_if<SqlColumnTypeDefinitions::Timestamp>(&type);
        // As text, the driver would hand out a money with its currency sign.
        if (auto const* const decimal = std::get_if<SqlColumnTypeDefinitions::Decimal>(&type);
            decimal != nullptr && decimal->precision != 0)
            return std::format("CAST({} AS NUMERIC({}, {}))", quotedColumn, decimal->precision, decimal->scale);
        if (timestamp == nullptr || !timestamp->withTimeZone)
            return {};
        return std::format("CASE WHEN isfinite({0}) AND EXTRACT(YEAR FROM {0}) BETWEEN 1 AND 9999 THEN to_char({0} AT TIME "
                           "ZONE 'UTC', 'YYYY-MM-DD HH24:MI:SS.US') "
                           "|| '+00:00' ELSE {0}::text END",
                           quotedColumn);
    }

    /// PostgreSQL's own text of a value, which it reads as the same value again.
    [[nodiscard]] std::string VerbatimColumnExpression(std::string_view quotedColumn) const override
    {
        return std::format("{}::text", quotedColumn);
    }

    /// A date may be `infinity`, or lie before the year 1 or after 9999. The driver makes another date of those.
    [[nodiscard]] std::string ForeignValuesCondition(SqlColumnTypeDefinition const& type,
                                                     std::string_view quotedColumn) const override
    {
        if (!PostgreSqlFormatter::AcceptsForeignValues(type))
            return {};
        return std::format("NOT isfinite({0}) OR EXTRACT(YEAR FROM {0}) NOT BETWEEN 1 AND 9999", quotedColumn);
    }

    /// The dates and the times without a zone. One with a zone is always read as text.
    [[nodiscard]] bool AcceptsForeignValues(SqlColumnTypeDefinition const& type) const noexcept override
    {
        using namespace SqlColumnTypeDefinitions;
        auto const* const timestamp = std::get_if<Timestamp>(&type);
        return std::holds_alternative<Date>(type) || std::holds_alternative<DateTime>(type)
               || (timestamp != nullptr && !timestamp->withTimeZone);
    }

    /// Undoes the SQLite formatter's answer.
    [[nodiscard]] bool StoresExactDecimals() const noexcept override
    {
        return true;
    }

    [[nodiscard]] std::string OwnRowsReference(std::string_view table) const override
    {
        return std::format("ONLY {}", table);
    }

    /// Undoes the SQLite formatter's answer.
    [[nodiscard]] bool IntegerPrimaryKeyCountsUp() const noexcept override
    {
        return false;
    }

    [[nodiscard]] std::string CurrentSchemaQuery() const override
    {
        return "SELECT current_schema()";
    }

    [[nodiscard]] std::string InheritanceQuery() const override
    {
        // to_jsonb: servers before PostgreSQL 10 have no partitions, and no such column.
        return "SELECT cn.nspname, c.relname, pn.nspname, p.relname, "
               "CASE WHEN to_jsonb(c)->>'relispartition' = 'true' THEN 1 ELSE 0 END "
               "FROM pg_inherits AS i JOIN pg_class AS c ON c.oid = i.inhrelid JOIN pg_class AS p ON p.oid = i.inhparent "
               "JOIN pg_namespace AS cn ON cn.oid = c.relnamespace JOIN pg_namespace AS pn ON pn.oid = p.relnamespace "
               "WHERE c.relkind IN ('r', 'p', 'f') AND p.relkind IN ('r', 'p')";
    }

    [[nodiscard]] std::string UndescribedPropertiesQuery() const override
    {
        return "SELECT n.nspname, c.relname, f.finding FROM ("
               "SELECT conrelid, CASE contype "
               "WHEN 'c' THEN 'the constraint \"' || conname || '\", ' || pg_get_constraintdef(oid) || ', is not archived' "
               "WHEN 'x' THEN 'the exclusion constraint \"' || conname || '\" is not archived' "
               "ELSE 'the foreign key \"' || conname || '\" is archived without its ' || concat_ws(' and ', "
               "CASE WHEN confmatchtype = 'f' THEN 'MATCH FULL' END, CASE WHEN condeferrable THEN 'DEFERRABLE' END) END "
               "FROM pg_constraint WHERE contype IN ('c', 'x') OR (contype = 'f' AND (confmatchtype = 'f' OR "
               "condeferrable)) "
               "UNION ALL SELECT i.indrelid, 'the index \"' || x.relname || '\" is archived without its INCLUDE columns' "
               "FROM pg_index AS i JOIN pg_class AS x ON x.oid = i.indexrelid "
               "WHERE (to_jsonb(i)->>'indnkeyatts')::int < i.indnatts "
               "UNION ALL SELECT i.indrelid, 'the ' || m.amname || ' index \"' || x.relname || '\" is archived as a plain "
               "one' "
               "FROM pg_index AS i JOIN pg_class AS x ON x.oid = i.indexrelid JOIN pg_am AS m ON m.oid = x.relam "
               "WHERE m.amname <> 'btree' AND i.indexprs IS NULL AND i.indpred IS NULL "
               "UNION ALL SELECT a.attrelid, 'the column \"' || a.attname || '\" has the type ' "
               "|| format_type(a.atttypid, a.atttypmod) || ', which is archived without its precision' "
               "FROM pg_attribute AS a JOIN pg_type AS t ON t.oid = a.atttypid "
               "WHERE a.attnum > 0 AND NOT a.attisdropped AND a.atttypmod >= 0 AND t.typname IN ('time', 'timetz') "
               "UNION ALL SELECT a.attrelid, 'the column \"' || a.attname || '\" is archived without its collation' "
               "FROM pg_attribute AS a JOIN pg_type AS t ON t.oid = a.atttypid "
               "WHERE a.attnum > 0 AND NOT a.attisdropped AND a.attcollation <> 0 AND a.attcollation <> t.typcollation"
               ") AS f(id, finding) JOIN pg_class AS c ON c.oid = f.id JOIN pg_namespace AS n ON n.oid = c.relnamespace "
               "WHERE c.relkind IN ('r', 'p') AND n.nspname NOT IN ('pg_catalog', 'information_schema') ORDER BY 1, 2, 3";
    }

    [[nodiscard]] bool DefaultDrawsFromSequence(std::string_view expression) const override
    {
        return expression.contains("nextval(");
    }

    [[nodiscard]] std::string_view CommonDefaultLiteral(CommonDefault value) const noexcept override
    {
        switch (value)
        {
            case CommonDefault::CurrentTimestamp:
            case CommonDefault::CurrentZonedTimestamp:
                return "CURRENT_TIMESTAMP";
            case CommonDefault::CurrentUtcTimestamp:
                return "timezone('utc'::text, now())";
            case CommonDefault::CurrentDate:
                return "CURRENT_DATE";
            case CommonDefault::CurrentTime:
                return "LOCALTIME";
            case CommonDefault::NewUuid:
                return "gen_random_uuid()";
        }
        return {};
    }

    [[nodiscard]] std::string ForeignKeyColumnsQuery(std::string_view schema, std::string_view table) const override
    {
        return std::format("SELECT x.conname, a.attname, t.relname, r.attname, "
                           "CASE WHEN t.relnamespace = s.relnamespace THEN 1 ELSE 0 END FROM pg_constraint AS x "
                           "CROSS JOIN LATERAL unnest(x.conkey, x.confkey) WITH ORDINALITY AS k(own, referenced, position) "
                           "JOIN pg_class AS s ON s.oid = x.conrelid JOIN pg_class AS t ON t.oid = x.confrelid "
                           "JOIN pg_attribute AS a ON a.attrelid = x.conrelid AND a.attnum = k.own "
                           "JOIN pg_attribute AS r ON r.attrelid = x.confrelid AND r.attnum = k.referenced "
                           "WHERE x.contype = 'f' AND x.conrelid = to_regclass({}) ORDER BY x.conname, k.position",
                           StringLiteral(FormatTableName(schema, table)));
    }

    /// Constraint names are unique within their table.
    [[nodiscard]] std::string ConstraintNameUseQuery(std::string_view schema,
                                                     std::string_view table,
                                                     std::string_view name) const override
    {
        return std::format("SELECT COUNT(*) FROM pg_constraint WHERE conname = {} AND conrelid = to_regclass({})",
                           StringLiteral(name),
                           StringLiteral(FormatTableName(schema, table)));
    }

    [[nodiscard]] std::string SchemaOfTableExpression(std::string_view table) const override
    {
        return std::format("(SELECT n.nspname FROM pg_class AS c JOIN pg_namespace AS n ON n.oid = c.relnamespace "
                           "WHERE c.oid = to_regclass({}))",
                           StringLiteral(QuoteIdentifier(table)));
    }

    /// @brief The statement that changes the type and the nullability of a column.
    ///
    /// Any value converts to text by itself, and is refused when it is too long; an explicit cast would cut it. Every
    /// other conversion has to be named, and there is none between a truth value and most numbers. The default of the
    /// column is not converted along with its values, so it is taken off and put back. A literal is converted at once,
    /// so that it stays one.
    /// @param table The quoted name of the table.
    /// @param command The column and its new type.
    /// @return The statement.
    [[nodiscard]] std::string AlterColumnStatement(std::string_view table,
                                                   SqlAlterTableCommands::AlterColumn const& command) const
    {
        using namespace SqlColumnTypeDefinitions;
        auto const column = QuoteIdentifier(command.columnName);
        auto const type = ColumnType(command.columnType);
        auto const* const nullability = command.nullable == SqlNullable::NotNull ? "SET" : "DROP";
        if (IsCharacterType(command.columnType))
            return std::format("ALTER TABLE {0} ALTER COLUMN {1} TYPE {2}, ALTER COLUMN {1} {3} NOT NULL;",
                               table,
                               column,
                               type,
                               nullability);

        auto const cast = std::format("(%s)::{}", type);
        auto fromNumber = cast;
        auto fromBool = cast;
        if (std::holds_alternative<Bool>(command.columnType))
            fromNumber = "(%s)::numeric <> 0";
        else if (IsNumericType(command.columnType))
            fromBool = std::format("(%s)::integer::{}", type);

        return std::format(R"(DO $alter$
DECLARE
    conversion TEXT;
    own_default TEXT;
BEGIN
    SELECT CASE t.typcategory WHEN 'N' THEN {3} WHEN 'B' THEN {4} ELSE {5} END, pg_get_expr(d.adbin, d.adrelid)
    INTO conversion, own_default
    FROM pg_attribute AS a JOIN pg_type AS t ON t.oid = a.atttypid
    LEFT JOIN pg_attrdef AS d ON d.adrelid = a.attrelid AND d.adnum = a.attnum AND COALESCE(to_jsonb(a)->>'attgenerated', '') = ''
    WHERE a.attrelid = to_regclass({1}) AND a.attname = {2};
    IF own_default IS NOT NULL THEN
        EXECUTE format('ALTER TABLE %s ALTER COLUMN %s DROP DEFAULT', {1}, {6});
    END IF;
    EXECUTE format('ALTER TABLE %1$s ALTER COLUMN %2$s TYPE %3$s USING %4$s, ALTER COLUMN %2$s {0} NOT NULL',
                   {1}, {6}, {7}, format(COALESCE(conversion, {5}), {6}));
    IF own_default IS NOT NULL THEN
        own_default := format(conversion, own_default);
        IF own_default ~ '^\((''[^'']*''(::[a-z ]+(\([0-9, ]+\))?)?|\(?-?[0-9.]+\)?(::[a-z ]+(\([0-9, ]+\))?)?|true|false)\)::' THEN
            EXECUTE 'SELECT quote_nullable((' || own_default || ')::text)' INTO own_default;
            own_default := own_default || '::' || {7};
        END IF;
        EXECUTE format('ALTER TABLE %s ALTER COLUMN %s SET DEFAULT %s', {1}, {6}, own_default);
    END IF;
END $alter$;)",
                           nullability,
                           StringLiteral(table),
                           StringLiteral(command.columnName),
                           StringLiteral(fromNumber),
                           StringLiteral(fromBool),
                           StringLiteral(cast),
                           StringLiteral(column),
                           StringLiteral(type));
    }

    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    [[nodiscard]] StringList AlterTable(std::string_view schemaName,
                                        std::string_view tableName,
                                        std::vector<SqlAlterTableCommand> const& commands) const override
    {
        std::stringstream sqlQueryString;

        int currentCommand = 0;
        for (SqlAlterTableCommand const& command: commands)
        {
            if (currentCommand > 0)
                sqlQueryString << '\n';
            ++currentCommand;

            using namespace SqlAlterTableCommands;
            sqlQueryString << std::visit(
                detail::overloaded {
                    [schemaName, tableName](RenameTable const& actualCommand) -> std::string {
                        return std::format("ALTER TABLE {} RENAME TO {};",
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(actualCommand.newTableName));
                    },
                    [schemaName, tableName, this](AddColumn const& actualCommand) -> std::string {
                        return std::format("ALTER TABLE {} ADD COLUMN {} {} {};",
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(actualCommand.columnName),
                                           ColumnType(actualCommand.columnType),
                                           actualCommand.nullable == SqlNullable::NotNull ? "NOT NULL" : "NULL");
                    },
                    [schemaName, tableName, this](AlterColumn const& actualCommand) -> std::string {
                        return AlterColumnStatement(FormatTableName(schemaName, tableName), actualCommand);
                    },
                    [schemaName, tableName](RenameColumn const& actualCommand) -> std::string {
                        return std::format("ALTER TABLE {} RENAME COLUMN {} TO {};",
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(actualCommand.oldColumnName),
                                           QuoteIdentifier(actualCommand.newColumnName));
                    },
                    [schemaName, tableName](DropColumn const& actualCommand) -> std::string {
                        return std::format("ALTER TABLE {} DROP COLUMN {};",
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(actualCommand.columnName));
                    },
                    [schemaName, tableName](AddIndex const& actualCommand) -> std::string {
                        using namespace std::string_view_literals;
                        auto const uniqueStr = actualCommand.unique ? "UNIQUE "sv : ""sv;
                        return std::format("CREATE {}INDEX {} ON {} ({});",
                                           uniqueStr,
                                           QuoteIdentifier(IndexName(schemaName, tableName, actualCommand.columnName)),
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(actualCommand.columnName));
                    },
                    [schemaName, tableName](DropIndex const& actualCommand) -> std::string {
                        return std::format(
                            "DROP INDEX {};",
                            QuoteIndex(
                                schemaName,
                                IndexNameOr(actualCommand.indexName, schemaName, tableName, actualCommand.columnName)));
                    },
                    [schemaName, tableName](AddForeignKey const& actualCommand) -> std::string {
                        // Idempotent ADD CONSTRAINT — re-applying a migration must be a no-op.
                        // PostgreSQL has no native `IF NOT EXISTS` for `ADD CONSTRAINT`, so the
                        // guard is expressed via `DO $$ … EXCEPTION WHEN duplicate_object …`.
                        return std::format(
                            "DO $$ BEGIN ALTER TABLE {} ADD {}; EXCEPTION WHEN duplicate_object THEN NULL; END $$;",
                            FormatTableName(schemaName, tableName),
                            BuildForeignKeyConstraint(schemaName,
                                                      tableName,
                                                      actualCommand.columnName,
                                                      actualCommand.referencedColumn,
                                                      actualCommand.constraintName));
                    },
                    [schemaName, tableName](DropForeignKey const& actualCommand) -> std::string {
                        return std::format("ALTER TABLE {} DROP CONSTRAINT {};",
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(ForeignKeyNameOr(
                                               actualCommand.constraintName, tableName, actualCommand.columnName)));
                    },
                    [schemaName, tableName](AddCompositeForeignKey const& actualCommand) -> std::string {
                        std::stringstream ss;
                        ss << "ALTER TABLE " << FormatTableName(schemaName, tableName) << " ADD CONSTRAINT "
                           << QuoteIdentifier(ForeignKeyNameOr(
                                  actualCommand.constraintName, tableName, std::span { actualCommand.columns }))
                           << " FOREIGN KEY (";

                        size_t i = 0;
                        for (auto const& col: actualCommand.columns)
                        {
                            if (i++ > 0)
                                ss << ", ";
                            ss << QuoteIdentifier(col);
                        }
                        auto const referencedSchemaName = actualCommand.referencedSchemaName.empty()
                                                              ? schemaName
                                                              : std::string_view { actualCommand.referencedSchemaName };
                        ss << ") REFERENCES " << FormatTableName(referencedSchemaName, actualCommand.referencedTableName)
                           << " (";

                        i = 0;
                        for (auto const& col: actualCommand.referencedColumns)
                        {
                            if (i++ > 0)
                                ss << ", ";
                            ss << QuoteIdentifier(col);
                        }
                        ss << ")" << ForeignKeyActionClauses(actualCommand.onDelete, actualCommand.onUpdate) << ";";
                        return ss.str();
                    },
                    [schemaName, tableName, this](AddColumnIfNotExists const& actualCommand) -> std::string {
                        // PostgreSQL has native IF NOT EXISTS support for ADD COLUMN
                        return std::format("ALTER TABLE {} ADD COLUMN IF NOT EXISTS {} {} {};",
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(actualCommand.columnName),
                                           ColumnType(actualCommand.columnType),
                                           actualCommand.nullable == SqlNullable::NotNull ? "NOT NULL" : "NULL");
                    },
                    [schemaName, tableName](DropColumnIfExists const& actualCommand) -> std::string {
                        // PostgreSQL has native IF EXISTS support for DROP COLUMN
                        return std::format("ALTER TABLE {} DROP COLUMN IF EXISTS {};",
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(actualCommand.columnName));
                    },
                    [schemaName, tableName](DropIndexIfExists const& actualCommand) -> std::string {
                        // PostgreSQL has native IF EXISTS support for DROP INDEX
                        return std::format(
                            "DROP INDEX IF EXISTS {};",
                            QuoteIndex(
                                schemaName,
                                IndexNameOr(actualCommand.indexName, schemaName, tableName, actualCommand.columnName)));
                    },
                },
                command);
        }

        return { sqlQueryString.str() };
    }

    [[nodiscard]] std::string QueryServerVersion() const override
    {
        return "SELECT version()";
    }

    /// The value keywords a PostgreSQL catalog reports for a default.
    static constexpr auto DefaultKeywords = std::array<std::string_view, 11> {
        "NULL",           "TRUE",      "FALSE",        "CURRENT_TIMESTAMP", "CURRENT_DATE", "CURRENT_TIME",
        "LOCALTIMESTAMP", "LOCALTIME", "CURRENT_USER", "SESSION_USER",      "CURRENT_ROLE",
    };
    /// Of those, the keywords that may take a precision, `CURRENT_TIMESTAMP(3)`.
    static constexpr auto DefaultPrecisionKeywords =
        std::array<std::string_view, 4> { "CURRENT_TIMESTAMP", "CURRENT_TIME", "LOCALTIMESTAMP", "LOCALTIME" };
    /// The functions a PostgreSQL default may call.
    static constexpr auto DefaultFunctions = std::array<std::string_view, 8> {
        "now",     "clock_timestamp", "statement_timestamp", "transaction_timestamp", "gen_random_uuid", "uuid_generate_v4",
        "nextval", "timezone",
    };
    /// The words a PostgreSQL type name may continue with (`character varying`, `timestamp without time zone`).
    static constexpr auto DefaultTypeNameWords =
        std::array<std::string_view, 6> { "varying", "precision", "without", "with", "time", "zone" };

    /// Literals (`X'..'`, `B'..'`, `N'..'`; not `E'..'`, which psqlODBC's scan of a statement misreads and
    /// pg_get_expr never writes), signed numbers, value keywords, calls of the clock,
    /// uuid and sequence functions, `::type` casts, AT TIME ZONE, CAST and ARRAY constructors.
    [[nodiscard]] std::optional<std::string> ColumnDefaultProblem(std::string_view expression) const override
    {
        return ColumnDefaultProblemIn(expression,
                                      ColumnDefaultGrammar { .functions = DefaultFunctions,
                                                             .keywords = DefaultKeywords,
                                                             .precisionKeywords = DefaultPrecisionKeywords,
                                                             .stringPrefixes = "XBN",
                                                             .digitStringPrefixes = "XB",
                                                             .typeNameWords = DefaultTypeNameWords,
                                                             .typeCasts = true,
                                                             .atTimeZone = true,
                                                             .arrayConstructors = true,
                                                             .castFunction = true,
                                                             .bracketNames = BracketIdentifierQuoting() });
    }

    /// A backslash in a string literal is an ordinary character, whatever the server, database or role
    /// default for @c standard_conforming_strings is; the defaults and literals restore writes rely on it.
    [[nodiscard]] StringList RestoreSessionStatements(RestoreSession /*session*/, std::size_t /*cacheSizeKB*/) const override
    {
        return { "SET standard_conforming_strings = on" };
    }

    /// psqlODBC reports the default as declared: undoes the query inherited from the SQLite formatter.
    [[nodiscard]] std::string DeclaredColumnDefaultsQuery(std::string_view /*schema*/,
                                                          std::string_view /*table*/) const override
    {
        return {};
    }

    /// PostgreSQL has no SQLite settings: undoes the PRAGMAs inherited from the SQLite formatter.
    [[nodiscard]] StringList SqliteSettingsStatements(SqliteConnectionSettings const& /*settings*/) const override
    {
        return {};
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// PostgreSQL has no SQLite settings: undoes the driver attribute inherited from the SQLite formatter.
    [[nodiscard]] SqlConnectionStringMap DriverConnectionAttributes(
        SqliteConnectionSettings const& /*settings*/) const override
    {
        return {};
    }
#endif

    /// PostgreSQL uses `pg_advisory_lock` / `pg_advisory_unlock`. Inline delegation
    /// keeps the vtable weak — see `SQLiteQueryFormatter::AdvisoryLockOps()` for
    /// the rationale.
    [[nodiscard]] SqlAdvisoryLockHandler const& AdvisoryLockOps() const override
    {
        return PostgreSqlAdvisoryLockOps();
    }

    /// PostgreSQL has a dedicated SQLSTATE for every recoverable condition.
    /// See `SQLiteQueryFormatter::AdvisoryLockOps()` for why this delegates.
    [[nodiscard]] SqlRetryClassifier const& RetryOps() const noexcept override
    {
        return PostgreSqlRetryOps();
    }

    /// The planner's tuple estimate of `pg_class`, which `ANALYZE` and autovacuum keep.
    [[nodiscard]] std::string_view TableRowCountEstimateQuery() const noexcept override
    {
        return "SELECT CAST(GREATEST(c.reltuples, 0) AS BIGINT) FROM pg_catalog.pg_class AS c "
               "JOIN pg_catalog.pg_namespace AS n ON n.oid = c.relnamespace "
               "WHERE n.nspname = ? AND c.relname = ?";
    }
};

} // namespace Lightweight
