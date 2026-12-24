// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../SqlQueryFormatter.hpp"
#include "SQLiteFormatter.hpp"

#include <reflection-cpp/reflection.hpp>

#include <cassert>
#include <format>

namespace Lightweight
{

class SqlServerQueryFormatter final: public SQLiteQueryFormatter
{
  protected:
    [[nodiscard]] bool StoresTemporalValuesAsText() const noexcept override
    {
        return false;
    }

  public:
    [[nodiscard]] bool RequiresTableRebuildForSchemaChange() const noexcept override
    {
        return false;
    }

    [[nodiscard]] bool SupportsBatchedSchemaIntrospection() const noexcept override
    {
        return true;
    }

    /// Undoes the SQLite formatter's answer.
    [[nodiscard]] bool SupportsIdentityColumns() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool IndexNamesAreTableScoped() const noexcept override
    {
        return true;
    }

    /// SqlSchema reads the indexes from `sys.indexes`, for one table or for all of them.
    [[nodiscard]] std::string IndexDefinitionsQuery(std::string_view /*schema*/, std::string_view /*table*/) const override
    {
        return {};
    }

    /// SqlSchema reads these from `sys.columns` and `sys.identity_columns`.
    [[nodiscard]] std::string ColumnDetailsQuery(std::string_view /*schema*/, std::string_view /*table*/) const override
    {
        return {};
    }

    /// The driver loses digits when it reads a DECIMAL as text, and the time zone of a DATETIMEOFFSET altogether.
    [[nodiscard]] std::string LosslessColumnExpression(SqlColumnTypeDefinition const& type,
                                                       std::string_view quotedColumn) const override
    {
        if (auto const* const decimal = std::get_if<SqlColumnTypeDefinitions::Decimal>(&type))
        {
            // The inner CAST does nothing to a DECIMAL column. MONEY and SMALLMONEY, which are described as
            // DECIMAL(19, 4), would otherwise be written with two decimals. The text needs room for a sign, a leading
            // zero and the decimal point.
            return std::format("CONVERT(VARCHAR({}), CAST({} AS DECIMAL({}, {})))",
                               decimal->precision + 3,
                               quotedColumn,
                               decimal->precision,
                               decimal->scale);
        }
        if (auto const* const timestamp = std::get_if<SqlColumnTypeDefinitions::Timestamp>(&type);
            timestamp != nullptr && timestamp->withTimeZone)
            return std::format("CONVERT(VARCHAR(34), {}, 121)", quotedColumn);
        return {};
    }

    [[nodiscard]] bool DistinguishesNarrowAndWideText() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool IdentifiersAreCaseInsensitive() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool HasNativeGuidType() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool ParameterStatusIdentifiesFailedRows() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool ComparesFixedCharWithPadSemantics() const noexcept override
    {
        return true;
    }

    /// SQL Server enforces its column types: undoes the SQLite formatter's answer.
    [[nodiscard]] bool ReportsUnconvertibleCellsAsNull() const noexcept override
    {
        return false;
    }

    /// The SQL Server driver converts every integer C type over its range: undoes the SQLite formatter's answer.
    [[nodiscard]] bool ConvertsNarrowIntegerCTypes() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool BoundsBulkLoadTransactionSize() const noexcept override
    {
        return false;
    }

    [[nodiscard]] bool SupportsSchemas() const noexcept override
    {
        return true;
    }

    /// SQL Server reads `[name]` up to a `]` that is not doubled.
    [[nodiscard]] BracketIdentifiers BracketIdentifierQuoting() const noexcept override
    {
        return BracketIdentifiers::DoubledClosingBracket;
    }

    [[nodiscard]] std::string CreateSchemaIfNotExists(std::string_view schema) const override
    {
        // CREATE SCHEMA must be the only statement of its batch, hence the EXEC.
        auto const identifier = DoubleQuoteCharacter(schema, '"');
        return std::format(R"(IF SCHEMA_ID(N'{}') IS NULL EXEC(N'CREATE SCHEMA "{}"'))",
                           DoubleQuoteCharacter(schema, '\''),
                           DoubleQuoteCharacter(identifier, '\''));
    }

    [[nodiscard]] StringList DropTable(std::string_view schemaName,
                                       std::string_view const& tableName,
                                       bool ifExists = false,
                                       bool cascade = false) const override
    {
        StringList result;

        if (cascade)
        {
            // Drop all FK constraints referencing this table first using dynamic SQL. An empty
            // schema means the connection's DEFAULT schema (SCHEMA_NAME()) — the same schema the
            // unqualified DROP TABLE below resolves to — NOT a hard-coded 'dbo': for users whose
            // default schema differs (e.g. one named after the login), a 'dbo' filter matches
            // nothing, the referencing FKs survive, and the DROP TABLE fails.
            std::string const schemaFilter = schemaName.empty() ? "SCHEMA_NAME()" : StringLiteral(schemaName);

            result.emplace_back(std::format(
                R"(DECLARE @sql NVARCHAR(MAX) = N'';
SELECT @sql = @sql + 'ALTER TABLE ' + QUOTENAME(OBJECT_SCHEMA_NAME(fk.parent_object_id)) + '.' + QUOTENAME(OBJECT_NAME(fk.parent_object_id)) + ' DROP CONSTRAINT ' + QUOTENAME(fk.name) + '; '
FROM sys.foreign_keys fk
WHERE OBJECT_NAME(fk.referenced_object_id) = {} AND OBJECT_SCHEMA_NAME(fk.referenced_object_id) = {};
EXEC sp_executesql @sql;)",
                StringLiteral(tableName),
                schemaFilter));
        }

        // Then drop the table
        if (ifExists)
            result.emplace_back(std::format("DROP TABLE IF EXISTS {};", FormatTableName(schemaName, tableName)));
        else
            result.emplace_back(std::format("DROP TABLE {};", FormatTableName(schemaName, tableName)));

        return result;
    }

    [[nodiscard]] std::string BinaryLiteral(std::span<uint8_t const> data) const override
    {
        std::string result;
        result.reserve((data.size() * 2) + 2);
        result += "0x";
        for (uint8_t byte: data)
            result += std::format("{:02X}", byte);
        return result;
    }

    /// @brief Emits a SQL Server string literal that round-trips arbitrary UTF-8
    /// content correctly under any database/connection code page.
    ///
    /// MSSQL parses the bytes between `'...'` (and `N'...'`) using the client/connection
    /// ANSI code page — *not* UTF-8. A UTF-8 multi-byte sequence like `0xC3 0xBC` (`ü`)
    /// embedded raw in `N'...'` is decoded as two separate CP-1252 characters (`Ã¼`),
    /// which:
    ///   1. garbles the stored value, and
    ///   2. inflates the perceived character count, causing legitimate 100-codepoint
    ///      strings to overflow `NVARCHAR(100)` with `String or binary data would be
    ///      truncated` (error 2628).
    ///
    /// The `N'...'` prefix alone is *not* enough: it tells MSSQL to store as Unicode,
    /// but doesn't change how the source bytes are decoded.
    ///
    /// To get exact round-tripping we split the literal at every non-ASCII codepoint
    /// and concatenate `NCHAR(N)` calls for each one:
    ///
    /// ```
    /// "EK-Min für x"  →  N'EK-Min f' + NCHAR(252) + N'r x'
    /// ```
    ///
    /// `NCHAR()` takes the Unicode codepoint as an integer and returns the matching
    /// `nchar(1)`. Concatenation with `+` glues the slices into one Unicode value
    /// MSSQL counts at exactly the codepoint length our application sees, so
    /// `lup-truncate`'s codepoint accounting matches the server's char accounting.
    ///
    /// Supplementary-plane codepoints (> U+FFFF) are emitted as a UTF-16 surrogate
    /// pair (two `NCHAR()` calls) — required for any potential emoji or rare CJK in
    /// the data.
    [[nodiscard]] std::string StringLiteral(std::string_view value) const noexcept override
    {
        return EncodeUnicodeLiteral(value);
    }

    [[nodiscard]] std::string StringLiteral(char value) const noexcept override
    {
        // Single-char path goes through the same encoder so the escaping rules
        // stay in one place. ASCII fast-paths produce `N'x'` directly.
        char const buf[1] = { value };
        return EncodeUnicodeLiteral(std::string_view { buf, 1 });
    }

    /// Text of ASCII characters alone needs no `N` prefix, and without one it leaves the index of a `VARCHAR` column
    /// usable; any other text is written as StringLiteral() writes it.
    [[nodiscard]] std::string TextLiteral(std::string_view value) const override
    {
        if (IsAscii(value))
            return SQLiteQueryFormatter::StringLiteral(value);
        return StringLiteral(value);
    }

    /// SQL Server declares the alias of the table to update in a FROM clause.
    [[nodiscard]] std::string Update(std::string_view table,
                                     std::string_view tableAlias,
                                     std::string_view setFields,
                                     std::string_view whereCondition) const override
    {
        if (tableAlias.empty())
            return SQLiteQueryFormatter::Update(table, tableAlias, setFields, whereCondition);
        auto const alias = QuoteIdentifier(tableAlias);
        return std::format("UPDATE {0} SET {1} FROM {2} AS {0}{3}", alias, setFields, FormatFromTable(table), whereCondition);
    }

    /// SQL Server names the table to delete from ahead of the FROM clause that declares its alias or joins it.
    [[nodiscard]] std::string Delete(std::string_view fromTable,
                                     std::string_view fromTableAlias,
                                     std::string_view tableJoins,
                                     std::string_view whereCondition) const override
    {
        if (fromTableAlias.empty() && tableJoins.empty())
            return SQLiteQueryFormatter::Delete(fromTable, fromTableAlias, tableJoins, whereCondition);
        auto const table = FormatFromTable(fromTable);
        if (fromTableAlias.empty())
            return std::format("DELETE {0} FROM {0}{1}{2}", table, tableJoins, whereCondition);
        return std::format("DELETE {0} FROM {1} AS {0}{2}{3}",
                           QuoteIdentifier(fromTableAlias),
                           table,
                           tableJoins,
                           whereCondition);
    }

  private:
    /// The most characters an `NVARCHAR(n)` value has; a longer one is `NVARCHAR(MAX)`.
    static constexpr std::size_t MaxBoundedNvarcharLength = 4000;

    /// Whether @p text holds ASCII characters alone.
    [[nodiscard]] static constexpr bool IsAscii(std::string_view text) noexcept
    {
        return std::ranges::all_of(text, [](char c) { return static_cast<unsigned char>(c) < 0x80; });
    }

    /// @brief Decodes the byte length of the UTF-8 sequence starting at `s[i]`.
    /// Returns `1` (and treats the byte as ASCII) for malformed lead bytes so the
    /// encoder always makes forward progress.
    static constexpr std::size_t Utf8SequenceLength(unsigned char c) noexcept
    {
        if (c < 0x80)
            return 1;
        if (c < 0xC0)
            return 1; // stray continuation; treat as 1 to advance
        if (c < 0xE0)
            return 2;
        if (c < 0xF0)
            return 3;
        return 4;
    }

    /// @brief Decodes one UTF-8 codepoint at `s[i]`. Returns the codepoint and the
    /// number of bytes consumed. Malformed sequences yield the lead byte verbatim
    /// as a single-byte codepoint so the encoder still produces *some* output.
    static constexpr std::pair<char32_t, std::size_t> DecodeUtf8(std::string_view s, std::size_t i) noexcept
    {
        auto const len = Utf8SequenceLength(static_cast<unsigned char>(s[i]));
        if (len == 1 || i + len > s.size())
            return { static_cast<char32_t>(static_cast<unsigned char>(s[i])), 1 };
        char32_t cp = 0;
        auto const lead = static_cast<unsigned char>(s[i]);
        switch (len)
        {
            case 2:
                cp = lead & 0x1F;
                break;
            case 3:
                cp = lead & 0x0F;
                break;
            case 4:
                cp = lead & 0x07;
                break;
            default:
                cp = lead;
                break; // unreachable given the early-return above
        }
        for (std::size_t k = 1; k < len; ++k)
            cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        return { cp, len };
    }

    /// @brief Encodes one codepoint into the running output. ASCII goes verbatim
    /// (with `'` doubled per SQL escaping); BMP non-ASCII becomes `NCHAR(N)`;
    /// supplementary-plane codepoints become a surrogate pair.
    static void AppendCodepoint(std::string& out, bool& inQuotedRun, char32_t cp)
    {
        auto const closeRun = [&] {
            if (inQuotedRun)
            {
                out += '\'';
                inQuotedRun = false;
            }
        };
        auto const openRun = [&] {
            if (!inQuotedRun)
            {
                if (!out.empty())
                    out += " + ";
                out += "N'";
                inQuotedRun = true;
            }
        };

        if (cp < 0x80)
        {
            openRun();
            if (cp == '\'')
                out += "''";
            else
                out += static_cast<char>(cp);
            return;
        }
        closeRun();
        if (!out.empty())
            out += " + ";
        if (cp <= 0xFFFF)
        {
            out += std::format("NCHAR({})", static_cast<unsigned>(cp));
            return;
        }
        // Supplementary plane: emit a UTF-16 surrogate pair.
        char32_t const adjusted = cp - 0x10000;
        char32_t const hi = 0xD800 + (adjusted >> 10);
        char32_t const lo = 0xDC00 + (adjusted & 0x3FF);
        out += std::format("NCHAR({}) + NCHAR({})", static_cast<unsigned>(hi), static_cast<unsigned>(lo));
    }

    /// @brief Top-level encoder: walks the UTF-8 input and emits a T-SQL expression
    /// that evaluates to the input string under any client code page. Empty inputs
    /// produce `N''` (the canonical empty Unicode literal).
    static std::string EncodeUnicodeLiteral(std::string_view value)
    {
        if (value.empty())
            return "N''";
        std::string out;
        out.reserve(value.size() + 4);
        // Joining parts none of which is NVARCHAR(MAX) cuts the result at 4000 characters, without an error.
        if (value.size() > MaxBoundedNvarcharLength && !IsAscii(value))
            out += "CAST(N'' AS NVARCHAR(MAX))";
        bool inQuotedRun = false;
        std::size_t i = 0;
        while (i < value.size())
        {
            auto const [cp, len] = DecodeUtf8(value, i);
            AppendCodepoint(out, inQuotedRun, cp);
            i += len;
        }
        if (inQuotedRun)
            out += '\'';
        return out;
    }

    /// Quotes @p table, qualified by @p schema unless it is empty, in SQL Server's bracket form.
    /// @param schema The schema name, or empty.
    /// @param table The table name.
    /// @return The bracket-quoted, optionally schema-qualified name.
    [[nodiscard]] static std::string QuoteBracketIdentifiers(std::string_view schema, std::string_view table)
    {
        if (schema.empty())
            return QuoteBracketIdentifier(table);
        return std::format("{}.{}", QuoteBracketIdentifier(schema), QuoteBracketIdentifier(table));
    }

  public:
    [[nodiscard]] std::string QualifiedTableName(std::string_view schema, std::string_view table) const override
    {
        return QuoteBracketIdentifiers(schema, table);
    }

    [[nodiscard]] std::string QueryLastInsertId(std::string_view /*tableName*/) const override
    {
        // Not SCOPE_IDENTITY(): the driver runs a prepared statement in a scope of its own, which has ended
        // by the time this query runs. See InsertReturningKey().
        return "SELECT @@IDENTITY";
    }

    /// @copydoc SqlQueryFormatter::InsertReturningKey
    [[nodiscard]] std::string InsertReturningKey(std::string_view insertStatement,
                                                 std::string_view /*keyColumn*/) const override
    {
        // One batch, thus one scope: a trigger's inserts do not change SCOPE_IDENTITY(). An OUTPUT clause
        // would not do, as SQL Server refuses it on a table that has triggers. NOCOUNT keeps the row count of
        // the INSERT from becoming the first result; it is reset when the prepared batch ends.
        return std::format("SET NOCOUNT ON; {}; SELECT CAST(SCOPE_IDENTITY() AS BIGINT)", insertStatement);
    }

    [[nodiscard]] std::string_view BooleanLiteral(bool literalValue) const noexcept override
    {
        return literalValue ? "1" : "0";
    }

    [[nodiscard]] std::string_view DateFunction() const noexcept override
    {
        return "GETDATE()";
    }

    [[nodiscard]] std::string_view ReadUncommittedTableHint() const noexcept override
    {
        return " WITH (READUNCOMMITTED)";
    }

    [[nodiscard]] std::string_view ReportRowCountsStatement() const noexcept override
    {
        return "SET NOCOUNT OFF";
    }

    /// The row count SQL Server keeps for the table's heap or clustered index in `sys.partitions`, read
    /// without touching the data and visible to anyone who can see the table (no `VIEW DATABASE STATE`).
    /// @return The query, bound with the schema name and then the table name.
    [[nodiscard]] std::string_view TableRowCountEstimateQuery() const noexcept override
    {
        return "SELECT COALESCE(SUM(p.rows), 0) FROM sys.partitions AS p "
               "JOIN sys.tables AS t ON t.object_id = p.object_id "
               "JOIN sys.schemas AS s ON s.schema_id = t.schema_id "
               "WHERE s.name = ? AND t.name = ? AND p.index_id IN (0, 1)";
    }

    [[nodiscard]] std::string SelectFirst(bool distinct,
                                          // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                                          std::string_view fields,
                                          std::string_view fromTable,
                                          std::string_view fromTableAlias,
                                          std::string_view tableJoins,
                                          std::string_view whereCondition,
                                          std::string_view orderBy,
                                          std::string_view groupBy,
                                          size_t count) const override
    {
        std::stringstream sqlQueryString;
        sqlQueryString << "SELECT";
        if (distinct)
            sqlQueryString << " DISTINCT";
        // Formatted, as a number written to a stream follows the global C++ locale (1000 becomes "1,000").
        sqlQueryString << std::format(" TOP {}", count);
        sqlQueryString << ' ' << fields;
        sqlQueryString << " FROM " << FormatFromTable(fromTable);
        if (!fromTableAlias.empty())
            sqlQueryString << " AS " << QuoteBracketIdentifier(fromTableAlias);
        sqlQueryString << tableJoins;
        sqlQueryString << whereCondition;
        sqlQueryString << groupBy;
        sqlQueryString << orderBy;
        return sqlQueryString.str();
    }

    [[nodiscard]] std::string SelectRange(bool distinct,
                                          // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                                          std::string_view fields,
                                          std::string_view fromTable,
                                          std::string_view fromTableAlias,
                                          std::string_view tableJoins,
                                          std::string_view whereCondition,
                                          std::string_view orderBy,
                                          std::string_view groupBy,
                                          std::size_t offset,
                                          std::size_t limit) const override
    {
        assert(!orderBy.empty());
        std::stringstream sqlQueryString;
        sqlQueryString << "SELECT ";
        if (distinct)
            sqlQueryString << "DISTINCT ";
        sqlQueryString << fields;
        sqlQueryString << " FROM " << FormatFromTable(fromTable);
        if (!fromTableAlias.empty())
            sqlQueryString << " AS " << QuoteBracketIdentifier(fromTableAlias);
        sqlQueryString << tableJoins;
        sqlQueryString << whereCondition;
        sqlQueryString << groupBy;
        sqlQueryString << orderBy;
        sqlQueryString << std::format(" OFFSET {} ROWS", offset);
        // A count is a BIGINT; one beyond it asks for all rows.
        if (std::in_range<int64_t>(limit))
            sqlQueryString << std::format(" FETCH NEXT {} ROWS ONLY", limit);
        return sqlQueryString.str();
    }

    [[nodiscard]] std::string ColumnType(SqlColumnTypeDefinition const& type) const override
    {
        using namespace SqlColumnTypeDefinitions;
        return std::visit(detail::overloaded {
                              [](Bigint const&) -> std::string { return "BIGINT"; },
                              [](Binary const& type) -> std::string {
                                  if (type.size == 0 || type.size > 8000)
                                      return "VARBINARY(MAX)";
                                  else
                                      return std::format("VARBINARY({})", type.size);
                              },
                              [](Bool const&) -> std::string { return "BIT"; },
                              [](Char const& type) -> std::string { return std::format("CHAR({})", type.size); },
                              [](Date const&) -> std::string { return "DATE"; },
                              [](DateTime const&) -> std::string { return "DATETIME"; },
                              [](Decimal const& type) -> std::string {
                                  // Without a precision (PostgreSQL's NUMERIC): the most digits SQL Server has, ten of
                                  // them after the point.
                                  if (type.precision == 0)
                                      return "DECIMAL(38, 10)";
                                  return std::format("DECIMAL({}, {})", type.precision, type.scale);
                              },
                              [](Guid const&) -> std::string { return "UNIQUEIDENTIFIER"; },
                              [](Integer const&) -> std::string { return "INTEGER"; },
                              [](NChar const& type) -> std::string { return std::format("NCHAR({})", type.size); },
                              [](NVarchar const& type) -> std::string {
                                  if (type.legacyLob)
                                      return "NTEXT";
                                  if (type.size == 0 || type.size > SqlOptimalMaxColumnSize)
                                      return "NVARCHAR(MAX)";
                                  else
                                      return std::format("NVARCHAR({})", type.size);
                              },
                              [](Real const& type) -> std::string {
                                  // REAL is FLOAT(24) (float32); a Real with precision > 24 (e.g.
                                  // an introspected float(53) column) must round-trip as FLOAT(53)
                                  // or restore silently narrows every double to float32.
                                  return type.precision > 24 ? "FLOAT(53)" : "REAL";
                              },
                              [](Smallint const&) -> std::string { return "SMALLINT"; },
                              [](Text const&) -> std::string { return "VARCHAR(MAX)"; },
                              [](Time const&) -> std::string { return "TIME"; },
                              // On SQL Server, `TIMESTAMP` is a deprecated synonym for `rowversion`: an
                              // 8-byte, server-generated, non-writable binary counter, not a point in
                              // time. Emit `DATETIME2` instead, so the column is an actual writable
                              // temporal type, matching `Light::SqlDateTime` on the C++ side.
                              [](Timestamp const& type) -> std::string {
                                  // 100 nanoseconds are the most SQL Server keeps, and what it keeps by default.
                                  constexpr auto MaxFractionDigits = 7;
                                  auto const digits = type.fractionDigits && *type.fractionDigits < MaxFractionDigits
                                                          ? std::format("({})", *type.fractionDigits)
                                                          : std::string {};
                                  return (type.withTimeZone ? "DATETIMEOFFSET" : "DATETIME2") + digits;
                              },
                              [](Tinyint const&) -> std::string { return "TINYINT"; },
                              [](VarBinary const& type) -> std::string {
                                  if (type.legacyLob)
                                      return "IMAGE";
                                  if (type.size == 0 || type.size > 8000)
                                      return "VARBINARY(MAX)";
                                  else
                                      return std::format("VARBINARY({})", type.size);
                              },
                              [](Varchar const& type) -> std::string {
                                  if (type.legacyLob)
                                      return "TEXT";
                                  if (type.size == 0 || type.size > SqlOptimalMaxColumnSize)
                                      return "VARCHAR(MAX)";
                                  else
                                      return std::format("VARCHAR({})", type.size);
                              },
                          },
                          type);
    }

    [[nodiscard]] std::string BuildColumnDefinition(SqlColumnDeclaration const& column) const override
    {
        std::stringstream sqlQueryString;
        sqlQueryString << QuoteIdentifier(column.name) << ' ' << ColumnType(column.type);

        if (column.required)
            sqlQueryString << " NOT NULL";

        if (column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT || column.identity)
        {
            auto const identity = column.identity.value_or(SqlIdentityDefinition {});
            sqlQueryString << std::format(" IDENTITY({},{})", identity.start, identity.increment);
        }

        if (column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT)
            sqlQueryString << " PRIMARY KEY";
        else if (column.primaryKey == SqlPrimaryKeyType::NONE && !column.index && column.unique)
            sqlQueryString << " UNIQUE";

        if (!column.defaultValue.empty())
            sqlQueryString << " DEFAULT " << ParenthesizedDefault(column.defaultValue);

        return sqlQueryString.str();
    }

    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    [[nodiscard]] StringList CreateTable(std::string_view schema,
                                         std::string_view tableName,
                                         std::vector<SqlColumnDeclaration> const& declaredColumns,
                                         std::vector<SqlCompositeForeignKeyConstraint> const& foreignKeys,
                                         bool ifNotExists = false) const override
    {
        auto const columns = WithKeyClause(declaredColumns);
        std::stringstream ss;

        // SQL Server doesn't have CREATE TABLE IF NOT EXISTS, use conditional block
        if (ifNotExists)
        {
            // Without a schema, the default schema of the user, where CREATE TABLE puts the table too.
            ss << std::format("IF NOT EXISTS (SELECT * FROM sys.tables WHERE name = {} AND schema_id = SCHEMA_ID({}))\n",
                              StringLiteral(tableName),
                              schema.empty() ? std::string {} : StringLiteral(schema));
        }

        ss << std::format("CREATE TABLE {} (", FormatTableName(schema, tableName));

        bool first = true;
        for (auto const& column: columns)
        {
            if (!first)
                ss << ",";
            first = false;
            ss << "\n    " << BuildColumnDefinition(column);
        }

        auto const primaryKeys = [&]() -> std::vector<std::string> {
            std::vector<std::pair<uint16_t, std::string>> indexedPrimaryKeys;
            for (auto const& col: columns)
                if (col.primaryKey != SqlPrimaryKeyType::NONE)
                    indexedPrimaryKeys.emplace_back(col.primaryKeyIndex, col.name);
            std::ranges::sort(indexedPrimaryKeys, [](auto const& a, auto const& b) { return a.first < b.first; });

            std::vector<std::string> primaryKeys;
            primaryKeys.reserve(indexedPrimaryKeys.size());
            for (auto const& [index, name]: indexedPrimaryKeys)
                primaryKeys.push_back(name);
            return primaryKeys;
        }();

        if (!primaryKeys.empty())
        {
            // A column that counts itself up and is the whole key has it in its definition (BuildColumnDefinition).
            bool hasIdentity = false;
            for (auto const& col: columns)
                if (col.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT)
                    hasIdentity = true;

            if (!hasIdentity)
            {
                ss << ",\n    PRIMARY KEY (";
                bool firstPk = true;
                for (auto const& pk: primaryKeys)
                {
                    if (!firstPk)
                        ss << ", ";
                    firstPk = false;
                    ss << QuoteIdentifier(pk);
                }
                ss << ")";
            }
        }

        if (!foreignKeys.empty())
        {
            for (auto const& fk: foreignKeys)
            {
                ss << ",\n    CONSTRAINT "
                   << QuoteIdentifier(fk.constraintName.empty() ? BuildForeignKeyConstraintName(tableName, fk.columns)
                                                                : fk.constraintName)
                   << " FOREIGN KEY (";

                size_t i = 0;
                for (auto const& col: fk.columns)
                {
                    if (i++ > 0)
                        ss << ", ";
                    ss << QuoteIdentifier(col);
                }

                ss << ") REFERENCES " << FormatTableName(schema, fk.referencedTableName) << " (";

                i = 0;
                for (auto const& col: fk.referencedColumns)
                {
                    if (i++ > 0)
                        ss << ", ";
                    ss << QuoteIdentifier(col);
                }
                ss << ")" << ForeignKeyActionClauses(fk.onDelete, fk.onUpdate, /*supportsRestrict=*/false);
            }
        }

        // Add single-column foreign keys that were defined inline in SQLite but need to be table-constraints here
        // or just appended if we didn't add them in BuildColumnDefinition (which we didn't).
        for (auto const& column: columns)
        {
            if (column.foreignKey)
            {
                auto reference = *column.foreignKey;
                // SQL Server has no RESTRICT; its NO ACTION refuses the change just the same.
                for (auto* const action: { &reference.onDelete, &reference.onUpdate })
                    if (*action == SqlForeignKeyAction::Restrict)
                        *action = SqlForeignKeyAction::NoAction;
                ss << ",\n    " << BuildForeignKeyConstraint(schema, tableName, column.name, reference);
            }
        }

        ss << "\n);";

        StringList result;
        result.emplace_back(ss.str());

        // Create Indexes
        for (SqlColumnDeclaration const& column: columns)
        {
            if (column.index && column.primaryKey == SqlPrimaryKeyType::NONE)
            {
                // primary keys are always indexed
                auto const indexName = IndexName(schema, tableName, column.name);
                auto const condition =
                    ifNotExists
                        ? std::format("IF NOT EXISTS (SELECT * FROM sys.indexes WHERE name = {} AND object_id = OBJECT_ID({}))\n",
                                      StringLiteral(indexName),
                                      StringLiteral(FormatTableName(schema, tableName)))
                        : std::string {};
                result.emplace_back(std::format("{}CREATE {}INDEX {} ON {} ({});",
                                                condition,
                                                column.unique ? "UNIQUE " : "",
                                                QuoteIdentifier(indexName),
                                                FormatTableName(schema, tableName),
                                                QuoteIdentifier(column.name)));
            }
        }

        return result;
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
                        // SQL Server has no `ALTER TABLE ... RENAME TO`; `sp_rename` takes the bracket-quoted
                        // object name and the new name as it is.
                        return std::format("EXEC sp_rename N'{}', N'{}';",
                                           DoubleQuoteCharacter(QuoteBracketIdentifiers(schemaName, tableName), '\''),
                                           DoubleQuoteCharacter(actualCommand.newTableName, '\''));
                    },
                    [schemaName, tableName, this](AddColumn const& actualCommand) -> std::string {
                        return std::format("ALTER TABLE {} ADD {} {} {};",
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(actualCommand.columnName),
                                           ColumnType(actualCommand.columnType),
                                           actualCommand.nullable == SqlNullable::NotNull ? "NOT NULL" : "NULL");
                    },
                    [schemaName, tableName, this](AlterColumn const& actualCommand) -> std::string {
                        return std::format("ALTER TABLE {} ALTER COLUMN {} {} {};",
                                           FormatTableName(schemaName, tableName),
                                           QuoteIdentifier(actualCommand.columnName),
                                           ColumnType(actualCommand.columnType),
                                           actualCommand.nullable == SqlNullable::NotNull ? "NOT NULL" : "NULL");
                    },
                    [schemaName, tableName](RenameColumn const& actualCommand) -> std::string {
                        // SQL Server has no `ALTER TABLE ... RENAME COLUMN`; `sp_rename` takes a
                        // bracket-quoted object name, with `]` doubled inside identifiers.
                        auto const objectName = QuoteBracketIdentifiers(schemaName, tableName) + '.'
                                                + QuoteBracketIdentifier(actualCommand.oldColumnName);
                        return std::format("EXEC sp_rename N'{}', N'{}', N'COLUMN';",
                                           DoubleQuoteCharacter(objectName, '\''),
                                           DoubleQuoteCharacter(actualCommand.newColumnName, '\''));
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
                        // SQL Server names an index within its table only.
                        return std::format("DROP INDEX {} ON {};",
                                           QuoteIdentifier(IndexNameOr(
                                               actualCommand.indexName, schemaName, tableName, actualCommand.columnName)),
                                           FormatTableName(schemaName, tableName));
                    },
                    [schemaName, tableName, this](AddForeignKey const& actualCommand) -> std::string {
                        // Idempotent ADD CONSTRAINT — re-applying a migration must be a no-op.
                        // SQL Server has no `ADD CONSTRAINT IF NOT EXISTS`, so the guard is
                        // expressed as `IF NOT EXISTS (SELECT … FROM sys.foreign_keys …)`. The name
                        // is unique within a schema only, hence the table.
                        auto const fkName =
                            ForeignKeyNameOr(actualCommand.constraintName, tableName, actualCommand.columnName);
                        return std::format(
                            "IF NOT EXISTS (SELECT 1 FROM sys.foreign_keys WHERE name = {0} AND parent_object_id = "
                            "OBJECT_ID({3})) ALTER TABLE {1} ADD {2};",
                            StringLiteral(fkName),
                            FormatTableName(schemaName, tableName),
                            BuildForeignKeyConstraint(schemaName, tableName, actualCommand.columnName, actualCommand.referencedColumn, fkName),
                            StringLiteral(FormatTableName(schemaName, tableName)));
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
                           << QuoteIdentifier(actualCommand.constraintName.empty()
                                                  ? BuildForeignKeyConstraintName(tableName, actualCommand.columns)
                                                  : actualCommand.constraintName)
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
                        ss << ")"
                           << ForeignKeyActionClauses(
                                  actualCommand.onDelete, actualCommand.onUpdate, /*supportsRestrict=*/false)
                           << ";";
                        return ss.str();
                    },
                    [schemaName, tableName, this](AddColumnIfNotExists const& actualCommand) -> std::string {
                        // SQL Server uses conditional IF NOT EXISTS
                        return std::format(
                            R"(IF NOT EXISTS (SELECT * FROM sys.columns WHERE object_id = OBJECT_ID({}) AND name = {})
ALTER TABLE {} ADD {} {} {};)",
                            StringLiteral(FormatTableName(schemaName, tableName)),
                            StringLiteral(actualCommand.columnName),
                            FormatTableName(schemaName, tableName),
                            QuoteIdentifier(actualCommand.columnName),
                            ColumnType(actualCommand.columnType),
                            actualCommand.nullable == SqlNullable::NotNull ? "NOT NULL" : "NULL");
                    },
                    [schemaName, tableName, this](DropColumnIfExists const& actualCommand) -> std::string {
                        // SQL Server uses conditional IF EXISTS
                        return std::format(
                            R"(IF EXISTS (SELECT * FROM sys.columns WHERE object_id = OBJECT_ID({}) AND name = {})
ALTER TABLE {} DROP COLUMN {};)",
                            StringLiteral(FormatTableName(schemaName, tableName)),
                            StringLiteral(actualCommand.columnName),
                            FormatTableName(schemaName, tableName),
                            QuoteIdentifier(actualCommand.columnName));
                    },
                    [schemaName, tableName, this](DropIndexIfExists const& actualCommand) -> std::string {
                        auto const indexName =
                            IndexNameOr(actualCommand.indexName, schemaName, tableName, actualCommand.columnName);
                        return std::format(
                            R"(IF EXISTS (SELECT * FROM sys.indexes WHERE name = {0} AND object_id = OBJECT_ID({1}))
DROP INDEX {2} ON {3};)",
                            StringLiteral(indexName),
                            StringLiteral(FormatTableName(schemaName, tableName)),
                            QuoteIdentifier(indexName),
                            FormatTableName(schemaName, tableName));
                    },
                },
                command);
        }

        return { sqlQueryString.str() };
    }

    [[nodiscard]] std::string IndexColumnsQuery(std::string_view schema, std::string_view table) const override
    {
        return std::format("SELECT i.name, COL_NAME(ic.object_id, ic.column_id) FROM sys.indexes AS i "
                           "JOIN sys.index_columns AS ic ON ic.object_id = i.object_id AND ic.index_id = i.index_id "
                           "WHERE i.object_id = OBJECT_ID({}) AND i.is_primary_key = 0 AND i.is_unique_constraint = 0 "
                           "AND ic.is_included_column = 0 AND i.name IS NOT NULL ORDER BY i.name, ic.key_ordinal",
                           StringLiteral(FormatTableName(schema, table)));
    }

    [[nodiscard]] std::string ForeignKeyColumnsQuery(std::string_view schema, std::string_view table) const override
    {
        return std::format("SELECT OBJECT_NAME(c.constraint_object_id), COL_NAME(c.parent_object_id, c.parent_column_id), "
                           "OBJECT_NAME(c.referenced_object_id), COL_NAME(c.referenced_object_id, c.referenced_column_id), "
                           "CASE WHEN OBJECT_SCHEMA_NAME(c.referenced_object_id) = OBJECT_SCHEMA_NAME(c.parent_object_id) "
                           "THEN 1 ELSE 0 END FROM sys.foreign_key_columns AS c WHERE c.parent_object_id = OBJECT_ID({}) "
                           "ORDER BY c.constraint_object_id, c.constraint_column_id",
                           StringLiteral(FormatTableName(schema, table)));
    }

    /// Constraints share the names of a schema with its tables and other objects.
    [[nodiscard]] std::string ConstraintNameUseQuery(std::string_view schema,
                                                     std::string_view table,
                                                     std::string_view name) const override
    {
        return std::format("SELECT COUNT(*) FROM sys.objects WHERE name = {} "
                           "AND schema_id = SCHEMA_ID(OBJECT_SCHEMA_NAME(OBJECT_ID({})))",
                           StringLiteral(name),
                           StringLiteral(FormatTableName(schema, table)));
    }

    [[nodiscard]] std::string SchemaOfTableExpression(std::string_view table) const override
    {
        return std::format("OBJECT_SCHEMA_NAME(OBJECT_ID({}))", StringLiteral(QuoteIdentifier(table)));
    }

    [[nodiscard]] std::string QueryServerVersion() const override
    {
        return "SELECT @@VERSION";
    }

    /// The value keywords a SQL Server catalog reports for a default.
    static constexpr auto DefaultKeywords = std::array<std::string_view, 2> { "NULL", "CURRENT_TIMESTAMP" };
    /// The functions a SQL Server default may call.
    static constexpr auto DefaultFunctions = std::array<std::string_view, 7> {
        "getdate", "getutcdate", "sysdatetime", "sysutcdatetime", "sysdatetimeoffset", "newid", "newsequentialid",
    };
    /// The words a SQL Server type name may continue with (`double precision`).
    static constexpr auto DefaultTypeNameWords = std::array<std::string_view, 2> { "varying", "precision" };

    /// Literals (`N'..'`), signed and `0x` numbers, value keywords, calls of the clock and uuid functions,
    /// CONVERT, CAST and NEXT VALUE FOR.
    [[nodiscard]] std::optional<std::string> ColumnDefaultProblem(std::string_view expression) const override
    {
        return ColumnDefaultProblemIn(expression,
                                      ColumnDefaultGrammar { .functions = DefaultFunctions,
                                                             .keywords = DefaultKeywords,
                                                             .precisionKeywords = {},
                                                             .stringPrefixes = "N",
                                                             .digitStringPrefixes = {},
                                                             .typeNameWords = DefaultTypeNameWords,
                                                             .convertFunction = true,
                                                             .castFunction = true,
                                                             .nextValueFor = true,
                                                             .hexNumbers = true,
                                                             .bracketNames = BracketIdentifierQuoting() });
    }

    /// SQL Server needs no session settings for a restore: undoes the PRAGMAs inherited from the SQLite formatter.
    [[nodiscard]] StringList RestoreSessionStatements(RestoreSession /*session*/, std::size_t /*cacheSizeKB*/) const override
    {
        return {};
    }

    /// The SQL Server driver reports the default as declared: undoes the query inherited from the SQLite formatter.
    [[nodiscard]] std::string DeclaredColumnDefaultsQuery(std::string_view /*schema*/,
                                                          std::string_view /*table*/) const override
    {
        return {};
    }

    /// SQL Server has no SQLite settings: undoes the PRAGMAs inherited from the SQLite formatter.
    [[nodiscard]] StringList SqliteSettingsStatements(SqliteConnectionSettings const& /*settings*/) const override
    {
        return {};
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// SQL Server has no SQLite settings: undoes the driver attribute inherited from the SQLite formatter.
    [[nodiscard]] SqlConnectionStringMap DriverConnectionAttributes(
        SqliteConnectionSettings const& /*settings*/) const override
    {
        return {};
    }
#endif

    /// Microsoft SQL Server uses `sp_getapplock` / `sp_releaseapplock`. Inline
    /// delegation keeps the vtable weak — see `SQLiteQueryFormatter::AdvisoryLockOps()`
    /// for the rationale.
    [[nodiscard]] SqlAdvisoryLockHandler const& AdvisoryLockOps() const override
    {
        return SqlServerAdvisoryLockOps();
    }

    /// SQL Server carries most transient conditions in the native error code, not the SQLSTATE.
    /// See `SQLiteQueryFormatter::AdvisoryLockOps()` for why this delegates.
    [[nodiscard]] SqlRetryClassifier const& RetryOps() const noexcept override
    {
        return SqlServerRetryOps();
    }
};

} // namespace Lightweight
