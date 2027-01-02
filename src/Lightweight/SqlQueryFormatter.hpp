// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Api.hpp"
#include "SqlColumnTypeDefinitions.hpp"
#include "SqlConnection.hpp"
#include "SqlQuery/MigrationPlan.hpp"
#include "SqlServerType.hpp"
#include "Utils.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

namespace Lightweight
{

class SqlAdvisoryLockHandler;
class SqlRetryClassifier;

/// @brief SQL that reads a database's catalog, for a driver without catalog functions (Driver::HasCatalogFunctions).
///
/// Each text is one statement; its parameters are bound as text; columns are read by position. The tables and
/// foreign-key texts return the result-set layouts of ODBC's SQLTables and SQLForeignKeys, so that
/// SqlSchema reads them with the readers of the ODBC path.
///
/// Every text reads one schema: the one named, else @ref defaultSchema. Where SQL takes the schema as a value it is a
/// parameter; where it takes it as an identifier, the text holds @c {0}, replaced by the schema's name quoted by
/// @c SqlQueryFormatter::QuoteIdentifier before the text is prepared. A name is never spliced in any other way.
struct SqlCatalogQueries
{
    /// The schema read when none is named.
    std::string_view defaultSchema;
    /// The schema of one name, when the connection has a schema of that name: one row, 1 name; none otherwise. One
    /// parameter: the name. A schema that is not there holds no table.
    std::string_view schemaNamed;
    /// The user tables of the schema, no views, in SQLTables' layout: 1 TABLE_CAT, 2 TABLE_SCHEM, 3 TABLE_NAME,
    /// 4 TABLE_TYPE ('TABLE'), 5 REMARKS. No parameter; the schema as @c {0}.
    std::string_view tables;
    /// As @ref tables, narrowed to the names matching one LIKE pattern escaped with @ref searchPatternEscape. One
    /// parameter: the pattern; the schema as @c {0}.
    std::string_view tablesLike;
    /// The escape character of @ref tablesLike's pattern.
    std::string_view searchPatternEscape;
    /// The columns of one table, in declaration order, without generated or hidden columns: 1 name, 2 declared type
    /// (text, empty for none), 3 not null (0/1), 4 default value (SQL text or NULL), 5 position in the primary key
    /// (0 for none). Two parameters: the table name and the schema.
    std::string_view columns;
    /// The foreign keys referencing one table, from every table, in SQLForeignKeys' layout (14 columns; 3 PKTABLE_NAME
    /// as the constraint spells it, 4 PKCOLUMN_NAME, 7 FKTABLE_NAME, 8 FKCOLUMN_NAME, 9 KEY_SEQ 1-based, 12 FK_NAME =
    /// the constraint's id within its table). Two parameters: the referenced table name, matched case-insensitively, and
    /// the schema; the schema also as @c {0}.
    std::string_view foreignKeysTo;
    /// The columns of one table with their position in the primary key, in the layout of SQLite's
    /// @c PRAGMA table_info: 1 cid, 2 name, 3 type, 4 notnull, 5 dflt_value, 6 pk (1-based position in the primary
    /// key, 0 for none). Two parameters: the table name and the schema.
    std::string_view primaryKeyColumns;
    /// The foreign keys of one table, one row per key column, in the layout of SQLite's @c PRAGMA foreign_key_list:
    /// 1 id (the constraint's id within its table), 2 seq (0-based), 3 table (the referenced table as the constraint
    /// spells it), 4 from, 5 to (NULL for the referenced primary key), 6 on_update, 7 on_delete, 8 match. Two
    /// parameters: the table name and the schema.
    std::string_view outgoingForeignKeys;
};

/// @brief The column type a declared type stands for in the catalog: SQLColumns' DATA_TYPE / COLUMN_SIZE /
/// DECIMAL_DIGITS / TYPE_NAME before SqlSchema's own name fix-ups.
struct SqlCatalogColumnType
{
    /// The column type.
    SqlColumnTypeDefinition type;
    /// COLUMN_SIZE; 0 for none.
    std::size_t size = 0;
    /// DECIMAL_DIGITS; 0 for none.
    std::uint16_t decimalDigits = 0;
    /// TYPE_NAME: the declared type as written.
    std::string typeName;
};

/// How a dialect reads a name between square brackets, `[name]`.
enum class BracketIdentifiers : std::uint8_t
{
    /// Not as a name: a bracket is no quote character (PostgreSQL).
    None,
    /// Up to the first closing bracket, which nothing escapes (SQLite).
    UpToFirstClosingBracket,
    /// Up to a closing bracket that is not doubled; `]]` stands for one inside the name (SQL Server).
    DoubledClosingBracket,
};

/// The sessions a restore opens, which set up differently (see SqlQueryFormatter::RestoreSessionStatements()).
enum class RestoreSession : std::uint8_t
{
    /// The session that creates the schemas and tables.
    CreateSchema,
    /// A worker session that loads table data.
    LoadData,
    /// The session that creates the indexes.
    CreateIndexes,
    /// The session that adds the foreign keys.
    AddForeignKeys,
};

/// A value of a column default that every dialect has, but under a name of its own.
enum class CommonDefault : std::uint8_t
{
    /// The date and time of the session.
    CurrentTimestamp,
    /// The moment, for a column with a time zone.
    CurrentZonedTimestamp,
    /// The date and time in UTC.
    CurrentUtcTimestamp,
    /// The date of the session.
    CurrentDate,
    /// The time of the session.
    CurrentTime,
    /// A new UUID.
    NewUuid,
};

/// The forms of column default a dialect accepts from an untrusted source, a backup archive (see
/// SqlQueryFormatter::ColumnDefaultProblem()): a value, optionally within parentheses, and nothing after it.
///
/// Every form is one a catalog of the dialect reports for a default: a string literal (`''` for a quote
/// inside it), a signed number, a value keyword, a call of a listed function, and the dialect's casts and
/// constructors. A form calling anything else - a function that is not listed, a subquery, an operator -
/// is not accepted: a default runs on every insert that omits its column, with the rights of the inserting
/// session. Nor is a comment or a control character, a line break among them, anywhere in the text, nor
/// `{`, `}` or `?` outside a plain string literal: where one of them ends, the reading of the text by the
/// database or by the ODBC driver, which scans a statement for parameter markers and escape sequences, and
/// this grammar's could part.
struct ColumnDefaultGrammar
{
    /// Functions a default may call, with values of these forms as arguments; matched ignoring letter case.
    std::span<std::string_view const> functions;
    /// Keywords that stand for a value (`NULL`, `CURRENT_TIMESTAMP`, ...), matched ignoring letter case.
    std::span<std::string_view const> keywords;
    /// Of those, the keywords that may take a precision, `CURRENT_TIMESTAMP(3)` (PostgreSQL).
    std::span<std::string_view const> precisionKeywords;
    /// Letters that may prefix a string literal (`N'..'`, `X'..'`, ...), upper case.
    std::string_view stringPrefixes;
    /// Of those, the prefixes whose literal holds hex or binary digits only (`X'..'`, `B'..'`), in which
    /// PostgreSQL does not read a doubled quote.
    std::string_view digitStringPrefixes;
    /// Words that may continue a type name after its first word (`character varying`, `timestamp
    /// without time zone`), lower case.
    std::span<std::string_view const> typeNameWords;
    /// Whether `value::type` casts are accepted (PostgreSQL).
    bool typeCasts = false;
    /// Whether `value AT TIME ZONE zone` is accepted (PostgreSQL).
    bool atTimeZone = false;
    /// Whether `ARRAY[value, ...]` constructors are accepted (PostgreSQL).
    bool arrayConstructors = false;
    /// Whether `CONVERT(type, value[, style])` is accepted (SQL Server).
    bool convertFunction = false;
    /// Whether `CAST(value AS type)` is accepted.
    bool castFunction = false;
    /// Whether `NEXT VALUE FOR sequence` is accepted (SQL Server).
    bool nextValueFor = false;
    /// Whether `0x...` binary literals are accepted (SQL Server).
    bool hexNumbers = false;
    /// Whether a lone `"text"` is a string literal (SQLite's legacy form, which its catalog reports as such).
    bool doubleQuotedStrings = false;
    /// How a bracketed type or sequence name reads (see SqlQueryFormatter::BracketIdentifierQuoting()).
    BracketIdentifiers bracketNames = BracketIdentifiers::None;
};

/// API to format SQL queries for different SQL dialects.
class [[nodiscard]] LIGHTWEIGHT_API SqlQueryFormatter
{
  public:
    /// Default constructor.
    SqlQueryFormatter() = default;
    /// Default move constructor.
    SqlQueryFormatter(SqlQueryFormatter&&) = default;
    /// Default copy constructor.
    SqlQueryFormatter(SqlQueryFormatter const&) = default;
    /// Default move assignment operator.
    SqlQueryFormatter& operator=(SqlQueryFormatter&&) = default;
    /// Default copy assignment operator.
    SqlQueryFormatter& operator=(SqlQueryFormatter const&) = default;
    virtual ~SqlQueryFormatter() = default;

    /// Converts a boolean value to a string literal.
    [[nodiscard]] virtual std::string_view BooleanLiteral(bool value) const noexcept = 0;

    /// Returns the SQL function name used to retrieve the current date.
    [[nodiscard]] virtual std::string_view DateFunction() const noexcept = 0;

    /// Converts a string value to a string literal.
    [[nodiscard]] virtual std::string StringLiteral(std::string_view value) const noexcept = 0;

    /// Converts a character value to a string literal.
    [[nodiscard]] virtual std::string StringLiteral(char value) const noexcept = 0;

    /// Converts a text value to a literal for a condition or a value of the query builder.
    ///
    /// Reads the same as StringLiteral(), but a dialect may write text it need not mark as Unicode more plainly.
    /// @param value The text, UTF-8.
    /// @return The literal.
    [[nodiscard]] virtual std::string TextLiteral(std::string_view value) const
    {
        return StringLiteral(value);
    }

    /// Converts a date to a literal that reads as the value a bound date is stored as.
    /// @param value The date.
    /// @return The literal.
    [[nodiscard]] virtual std::string TemporalLiteral(SqlDate const& value) const;

    /// Converts a time of day to a literal that reads as the value a bound time is stored as.
    /// @param value The time.
    /// @return The literal.
    [[nodiscard]] virtual std::string TemporalLiteral(SqlTime const& value) const;

    /// Converts a timestamp to a literal that reads as the value a bound timestamp is stored as.
    /// @param value The timestamp.
    /// @return The literal.
    [[nodiscard]] virtual std::string TemporalLiteral(SqlDateTime const& value) const;

    /// Converts a binary value to a hex-encoded string literal.
    [[nodiscard]] virtual std::string BinaryLiteral(std::span<uint8_t const> data) const = 0;

    /// Writes a binary value as the default of a column, in a form ColumnDefaultProblem() accepts.
    /// @param data The bytes.
    /// @return The literal.
    [[nodiscard]] virtual std::string BinaryDefaultLiteral(std::span<uint8_t const> data) const
    {
        return BinaryLiteral(data);
    }

    /// Whether dates and times are stored, and so compared, as text.
    /// @return `true` for SQLite; the other databases have types for them.
    [[nodiscard]] virtual bool StoresTemporalValuesAsText() const noexcept
    {
        return false;
    }

    /// Quotes @p name as an identifier: between double quotes, with every double quote it holds doubled -
    /// the quoting every supported dialect accepts - so that any name, one taken from the catalog
    /// included, can be spliced into statement text without ending the identifier early.
    /// @param name The identifier, as the catalog spells it.
    /// @return The quoted identifier.
    [[nodiscard]] static std::string QuoteIdentifier(std::string_view name);

    /// Appends @p name to @p out as QuoteIdentifier() would return it, without building a temporary.
    /// @param out The string the quoted identifier is appended to.
    /// @param name The identifier, as the catalog spells it. It must not point into @p out, which may reallocate.
    static void AppendQuotedIdentifier(std::string& out, std::string_view name);

    /// Formats a qualified table name with proper quoting for this database.
    /// @param schema The schema name (can be empty for default schema)
    /// @param table The table name
    /// @return The properly quoted qualified table name (e.g., "schema"."table" or [schema].[table])
    [[nodiscard]] virtual std::string QualifiedTableName(std::string_view schema, std::string_view table) const = 0;

    /// Quotes the name of a table as a statement refers to it: a name already quoted (see QualifiedTableName()) is
    /// used as it is, any other is quoted as one identifier.
    /// @param table The table name, plain or already quoted, or an alias.
    /// @return The name as it goes into the statement, also in front of a column.
    [[nodiscard]] std::string QuoteTableReference(std::string_view table) const
    {
        return FormatTableReference(table, BracketIdentifierQuoting());
    }

    /// Like QuoteTableReference(), for where the dialect is not known: a name quoted for any of them is used as it is.
    /// @param table The table name, plain or already quoted, or an alias.
    /// @return The name as it goes in front of a column.
    [[nodiscard]] static std::string QuoteTableOfColumn(std::string_view table)
    {
        return detail::IsQuotedIdentifierChain(table) ? std::string { table } : QuoteIdentifier(table);
    }

    /// Quotes a column together with its table.
    /// @param table The table name, plain or already quoted, or an alias.
    /// @param column The name of the column.
    /// @return The column as it goes into a statement.
    [[nodiscard]] std::string QuoteColumnReference(std::string_view table, std::string_view column) const
    {
        return WithColumn(QuoteTableReference(table), column);
    }

    /// Like QuoteColumnReference(), for where the dialect is not known (see QuoteTableOfColumn()).
    /// @param table The table name, plain or already quoted, or an alias.
    /// @param column The name of the column.
    /// @return The column as it goes into a statement.
    [[nodiscard]] static std::string QuoteColumnOfTable(std::string_view table, std::string_view column)
    {
        return WithColumn(QuoteTableOfColumn(table), column);
    }

    /// Constructs an SQL INSERT query.
    ///
    /// @param intoTable The table to insert into.
    /// @param fields The fields to insert into.
    /// @param values The values to insert.
    ///
    /// The fields and values must be in the same order.
    [[nodiscard]] virtual std::string Insert(std::string_view intoTable,
                                             std::string_view fields,
                                             std::string_view values) const = 0;

    /// Constructs an SQL INSERT query with a schema prefix.
    [[nodiscard]] virtual std::string Insert(std::string_view schema,
                                             std::string_view intoTable,
                                             std::string_view fields,
                                             std::string_view values) const = 0;

    /// Constructs the query for the last generated ID, to be run on the connection of the insert.
    ///
    /// The databases remember the last ID per session, or per sequence, but not per statement. If a trigger
    /// on the table inserts into another table with generated IDs, SQL Server answers with the ID of that
    /// one. Use @ref InsertReturningKey to get the ID from the insert itself.
    ///
    /// @param tableName The table inserted into, or empty if it is unknown.
    [[nodiscard]] virtual std::string QueryLastInsertId(std::string_view tableName) const = 0;

    /// Extends an INSERT statement so that its result set is the key that the database generated for the row.
    ///
    /// @param insertStatement The statement, inserting one row.
    /// @param keyColumn The column whose value the database generates.
    /// @return The statement to run instead; its first result has one row with one column. Empty where
    ///         @ref QueryLastInsertId is exact already, so that a second query is as good.
    [[nodiscard]] virtual std::string InsertReturningKey([[maybe_unused]] std::string_view insertStatement,
                                                         [[maybe_unused]] std::string_view keyColumn) const
    {
        return {};
    }

    /// Constructs an SQL SELECT query for all rows.
    ///
    /// In all Select* functions @p groupBy is the GROUP BY clause followed by the HAVING clause, if the
    /// query has one, and has to be emitted as one piece between the WHERE and the ORDER BY clause.
    [[nodiscard]] virtual std::string SelectAll(bool distinct,
                                                std::string_view fields,
                                                std::string_view fromTable,
                                                std::string_view fromTableAlias,
                                                std::string_view tableJoins,
                                                std::string_view whereCondition,
                                                std::string_view orderBy,
                                                std::string_view groupBy) const = 0;

    /// Constructs an SQL SELECT query for the first row.
    ///
    /// When @p groupBy is non-empty it is emitted between the WHERE and the ORDER BY clause, so
    /// the row limit given by @p count applies to the grouped result set.
    [[nodiscard]] virtual std::string SelectFirst(bool distinct,
                                                  std::string_view fields,
                                                  std::string_view fromTable,
                                                  std::string_view fromTableAlias,
                                                  std::string_view tableJoins,
                                                  std::string_view whereCondition,
                                                  std::string_view orderBy,
                                                  std::string_view groupBy,
                                                  size_t count) const = 0;

    /// Constructs an SQL SELECT query for a range of rows.
    [[nodiscard]] virtual std::string SelectRange(bool distinct,
                                                  std::string_view fields,
                                                  std::string_view fromTable,
                                                  std::string_view fromTableAlias,
                                                  std::string_view tableJoins,
                                                  std::string_view whereCondition,
                                                  std::string_view orderBy,
                                                  std::string_view groupBy,
                                                  std::size_t offset,
                                                  std::size_t limit) const = 0;

    /// Constructs an SQL SELECT query retrieve the count of rows matching the given condition.
    ///
    /// When @p groupBy is non-empty the query counts the rows of each group, i.e. it yields one
    /// row per group rather than a single total.
    [[nodiscard]] virtual std::string SelectCount(bool distinct,
                                                  std::string_view fromTable,
                                                  std::string_view fromTableAlias,
                                                  std::string_view tableJoins,
                                                  std::string_view whereCondition,
                                                  std::string_view groupBy) const = 0;

    /// Constructs an SQL SELECT query to count the distinct rows of a projection.
    ///
    /// The rows are counted over a sub-select, so the projected columns must have different names.
    /// @param fields The projection whose distinct rows are counted.
    /// @param fromTable The table to select from.
    /// @param fromTableAlias The alias of the table, or empty.
    /// @param tableJoins The joins.
    /// @param whereCondition The WHERE clause.
    /// @return The query; its result is one row with the count.
    [[nodiscard]] virtual std::string SelectCountDistinct(std::string_view fields,
                                                          std::string_view fromTable,
                                                          std::string_view fromTableAlias,
                                                          std::string_view tableJoins,
                                                          std::string_view whereCondition) const;

    /// Constructs an SQL UPDATE query.
    [[nodiscard]] virtual std::string Update(std::string_view table,
                                             std::string_view tableAlias,
                                             std::string_view setFields,
                                             std::string_view whereCondition) const = 0;

    /// Constructs an SQL DELETE query.
    [[nodiscard]] virtual std::string Delete(std::string_view fromTable,
                                             std::string_view fromTableAlias,
                                             std::string_view tableJoins,
                                             std::string_view whereCondition) const = 0;

    /// Alias for a list of SQL statement strings.
    using StringList = std::vector<std::string>;

    /// Convert the given column type definition to the SQL type.
    [[nodiscard]] virtual std::string ColumnType(SqlColumnTypeDefinition const& type) const = 0;

    /// Constructs an SQL CREATE TABLE query.
    ///
    /// @param schema The schema name of the table to create.
    /// @param tableName The name of the table to create.
    /// @param columns The columns of the table.
    /// @param foreignKeys The foreign key constraints of the table.
    /// @param ifNotExists If true, generates CREATE TABLE IF NOT EXISTS instead of CREATE TABLE.
    [[nodiscard]] virtual StringList CreateTable(std::string_view schema,
                                                 std::string_view tableName,
                                                 std::vector<SqlColumnDeclaration> const& columns,
                                                 std::vector<SqlCompositeForeignKeyConstraint> const& foreignKeys,
                                                 bool ifNotExists = false) const = 0;

    /// Constructs an SQL ALTER TABLE query.
    [[nodiscard]] virtual StringList AlterTable(std::string_view schema,
                                                std::string_view tableName,
                                                std::vector<SqlAlterTableCommand> const& commands) const = 0;

    /// Constructs an SQL DROP TABLE query.
    ///
    /// @param schema The schema name of the table to drop.
    /// @param tableName The name of the table to drop.
    /// @param ifExists If true, generates DROP TABLE IF EXISTS instead of DROP TABLE.
    /// @param cascade If true, drops all foreign key constraints referencing this table first.
    [[nodiscard]] virtual StringList DropTable(std::string_view schema,
                                               std::string_view const& tableName,
                                               bool ifExists = false,
                                               bool cascade = false) const = 0;

    /// Returns the SQL query to retrieve the full server version string.
    ///
    /// This query returns detailed version information specific to each database:
    /// - SQL Server: Returns result of SELECT @@VERSION (includes build, edition, OS info)
    /// - PostgreSQL: Returns result of SELECT version() (includes build info)
    /// - SQLite: Returns result of SELECT sqlite_version()
    [[nodiscard]] virtual std::string QueryServerVersion() const = 0;

    /// Retrieves the SQL query formatter for SQLite.
    static SqlQueryFormatter const& Sqlite();

    /// Retrieves the SQL query formatter for Microsoft SQL server.
    static SqlQueryFormatter const& SqlServer();

    /// Retrieves the SQL query formatter for PostgreSQL.
    static SqlQueryFormatter const& PostgrSQL();

    /// Retrieves the SQL query formatter for the given SqlServerType.
    static SqlQueryFormatter const* Get(SqlServerType serverType) noexcept;

    /// @brief Whether the dialect must rebuild a table to apply an `ALTER TABLE` schema change that it
    /// cannot express in place — adding/dropping a foreign-key constraint, or altering a column's
    /// type/nullability (`ALTER TABLE … ADD/DROP CONSTRAINT` / `… ALTER COLUMN`).
    ///
    /// SQLite returns `true`; every other backend defaults to `false`. The migration executor consults
    /// this (via @ref SqlConnection::RequiresTableRebuildForSchemaChange) to decide whether to take the
    /// table-rebuild path for the `-- LIGHTWEIGHT_SQLITE_GUARD:` sentinels these dialects emit.
    [[nodiscard]] virtual bool RequiresTableRebuildForSchemaChange() const noexcept
    {
        return false;
    }

    /// @brief The per-table hint that asks for a dirty read (READ UNCOMMITTED) of one table in a SELECT.
    ///
    /// Rendered right after a table reference (and its alias) in the FROM clause and in each JOIN of a
    /// query built with @ref SqlSelectQueryBuilder::ReadUncommitted. Only that statement is affected;
    /// the connection's transaction isolation level is left alone.
    ///
    /// Defaults to an empty string, meaning the dialect has no per-table hint and renders the
    /// statement unchanged. SQL Server returns `" WITH (READUNCOMMITTED)"`.
    ///
    /// @return The hint text including its leading space, or an empty string. The text must stay
    ///         valid for as long as the formatter does.
    [[nodiscard]] virtual std::string_view ReadUncommittedTableHint() const noexcept
    {
        return {};
    }

    /// @brief Whether the dialect provides a batched, whole-database schema-introspection
    /// fast path that `SqlSchema::ReadAllTables` can use instead of the per-table ODBC
    /// catalog loop.
    ///
    /// Defaults to `false`, meaning the generic per-table catalog reader is used.
    /// SQL Server returns `true`: it can answer the entire schema with a handful of
    /// `sys.*` queries, collapsing thousands of per-table round-trips into a few.
    /// The batched path must produce byte-identical schema metadata to the legacy path.
    ///
    /// @return `true` if the dialect supports the batched fast path, `false` otherwise.
    [[nodiscard]] virtual bool SupportsBatchedSchemaIntrospection() const noexcept
    {
        return false;
    }

    /// @brief The SQL catalog of this dialect, read by SqlSchema on a driver without catalog functions
    /// (Driver::HasCatalogFunctions).
    /// @return The SQL catalog of this dialect, or nullptr when it has none.
    [[nodiscard]] virtual SqlCatalogQueries const* CatalogQueries() const noexcept
    {
        return nullptr;
    }

    /// @brief The catalog column type of a declared type, as the SQL catalog reports it.
    /// @param declaredType The declared type of a column, as its definition writes it.
    /// @return The catalog column type of @p declaredType, or std::nullopt when this dialect has no SQL catalog.
    [[nodiscard]] virtual std::optional<SqlCatalogColumnType> CatalogColumnType(
        [[maybe_unused]] std::string_view declaredType) const
    {
        return std::nullopt;
    }

    /// @brief Whether the dialect treats narrow (`CHAR`/`VARCHAR`) and wide
    /// (`NCHAR`/`NVARCHAR`) text as distinct types — distinct enough that a foreign key
    /// between them is rejected and changing a column between them needs its dependent
    /// constraints and indexes dropped first.
    ///
    /// Defaults to `false` (PostgreSQL and SQLite store both the same way). SQL Server
    /// returns `true`.
    ///
    /// @return `true` if narrow and wide text are distinct types in this dialect.
    [[nodiscard]] virtual bool DistinguishesNarrowAndWideText() const noexcept
    {
        return false;
    }

    /// @brief Largest number of values this dialect should be handed in a single `WHERE ... IN (...)`
    /// predicate.
    ///
    /// The batched relation loading behind `Query<Record>().With<&Record::relation>()` resolves a whole
    /// result set through `IN` predicates over the collected keys. Those keys are rendered as literals,
    /// so a large batch would otherwise produce one enormous expression — SQL Server raises
    /// "an expression services limit has been reached", and SQLite has its own parser limits. Splitting
    /// the batch into chunks of this size keeps every generated statement inside what the dialect
    /// accepts; the cost is one extra round-trip per chunk, still a constant number of queries per
    /// relation instead of one per record.
    ///
    /// @return The maximum number of values per `IN` predicate. Defaults to 1000 for every dialect.
    [[nodiscard]] virtual size_t MaxInPredicateValues() const noexcept
    {
        return 1000;
    }

    /// @brief Builds the canonical foreign-key constraint name for a set of columns.
    ///
    /// Produces `FK_<table>_<col1>[_<col2>…]`. A single-column FK collapses to
    /// `FK_<table>_<col>`; a composite FK includes every column so that a composite
    /// FK whose first column matches an existing single-column FK doesn't collide
    /// on the constraint name (which MSSQL enforces as globally unique per DB).
    ///
    /// Consumers include the SQL Server, PostgreSQL and SQLite formatters —
    /// centralising the convention here keeps CREATE/ALTER emission in sync with
    /// DROP CONSTRAINT lookup (e.g. `SQLiteRebuildDropForeignKey`).
    ///
    /// A name longer than @ref MaxConstraintNameLength is cut and ends in a hash of the whole name: PostgreSQL
    /// cuts identifiers to 63 bytes by itself, which gave different keys of a table with a long name the same one.
    template <typename Range>
    [[nodiscard]] static std::string BuildForeignKeyConstraintName(std::string_view tableName, Range const& columns)
    {
        std::string name { "FK_" };
        name.append(tableName);
        for (auto const& col: columns)
        {
            name.push_back('_');
            name.append(col);
        }
        return ShortenConstraintName(std::move(name));
    }

    /// The longest constraint name every supported database keeps as it is, in bytes.
    static constexpr std::size_t MaxConstraintNameLength = 63;

    /// @brief Shortens a constraint name to @ref MaxConstraintNameLength, keeping different names different.
    /// @param name The name.
    /// @return @p name when it is short enough, otherwise its beginning followed by a hash of all of it.
    [[nodiscard]] static std::string ShortenConstraintName(std::string name);

    /// @brief Shortens a name, keeping different names different.
    /// @param name The name.
    /// @param maxLength The most bytes the result has; at least 18.
    /// @return @p name when it is short enough, otherwise its beginning followed by a hash of all of it.
    [[nodiscard]] static std::string ShortenName(std::string name, std::size_t maxLength);

    /// @brief The clauses that name the actions of a foreign key, `" ON DELETE CASCADE"` and so on.
    /// @param onDelete What happens when the referenced row is deleted.
    /// @param onUpdate What happens when the referenced key is changed.
    /// @param supportsRestrict Whether the dialect has `RESTRICT`; without it, that action is left out.
    /// @return The clauses, each with a space before it; empty when both are the default.
    [[nodiscard]] static std::string ForeignKeyActionClauses(SqlForeignKeyAction onDelete,
                                                             SqlForeignKeyAction onUpdate,
                                                             bool supportsRestrict = true);

    /// @brief Builds a query that lists the key columns of the indexes of a table, for the migration runner.
    ///
    /// One row per key column, ordered by index and position: the index name, the column name. Indexes that back
    /// a primary key or a unique constraint are left out.
    /// @param schema The schema of the table; empty for the default one.
    /// @param table The table.
    /// @return The query; empty when the dialect cannot answer it.
    [[nodiscard]] virtual std::string IndexColumnsQuery([[maybe_unused]] std::string_view schema,
                                                        [[maybe_unused]] std::string_view table) const
    {
        return {};
    }

    /// @brief Builds a query that lists the columns of the foreign keys of a table, for the migration runner.
    ///
    /// One row per column, ordered by key and position: the constraint name (a number where the dialect does not
    /// report names), the column, the referenced table, the referenced column (NULL when the clause names none),
    /// and 1 when the referenced table is in the schema of @p table, otherwise 0.
    /// @param schema The schema of the table; empty for the default one.
    /// @param table The table.
    /// @return The query; empty when the dialect cannot answer it.
    [[nodiscard]] virtual std::string ForeignKeyColumnsQuery([[maybe_unused]] std::string_view schema,
                                                             [[maybe_unused]] std::string_view table) const
    {
        return {};
    }

    /// @brief Builds a query that counts what already has a name that a new constraint of a table wants.
    /// @param schema The schema of the table; empty for the default one.
    /// @param table The table.
    /// @param name The constraint name.
    /// @return The query; empty when constraint names need not be unique.
    [[nodiscard]] virtual std::string ConstraintNameUseQuery(std::string_view schema,
                                                             std::string_view table,
                                                             std::string_view name) const = 0;

    /// @brief SQL expression for the schema that an unqualified table name refers to in this session.
    /// @param table The table.
    /// @return The expression; empty when the dialect has no schemas.
    [[nodiscard]] virtual std::string SchemaOfTableExpression([[maybe_unused]] std::string_view table) const
    {
        return {};
    }

    /// @brief Builds a query that lists the key columns of every index of a table, for SqlSchema.
    ///
    /// One row per key column, ordered by index name and position: 1 the index name, 2 whether it is unique (0/1),
    /// 3 the column (NULL for an expression), 4 whether the column is in descending order (0/1), 5 whether the index has
    /// a filter (0/1), and 6 what else sets the index apart (see SqlSchema::IndexDefinition::peculiarity), or NULL.
    /// The index of the primary key and those of unique constraints are listed too.
    /// @param schema The schema of the table; empty for the default one.
    /// @param table The table.
    /// @return The query; empty when SqlSchema reads the indexes of this dialect otherwise.
    [[nodiscard]] virtual std::string IndexDefinitionsQuery([[maybe_unused]] std::string_view schema,
                                                            [[maybe_unused]] std::string_view table) const
    {
        return {};
    }

    /// @brief Builds a query for what the driver's catalog does not tell about the columns of a table, for SqlSchema.
    ///
    /// A 10th column, if any, is the text of CREATE TABLE where that may declare the column as AUTOINCREMENT.
    ///
    /// One row per column: 1 the name, 2 whether the column is computed from others (0/1), 3 how it counts itself up
    /// (0 not, 1 unless the insert gives a value, 2 always), 4 the first value and 5 the step of that (NULL for none),
    /// 6 whether its type has a length or a precision that the declaration leaves out (0/1), 7 the declared digits after
    /// the second of a timestamp (NULL for none), 8 the type as it is declared where the driver may describe another one
    /// (NULL otherwise), 9 whether the default draws from a sequence that belongs to the column (0/1).
    /// @param schema The schema of the table; empty for the default one.
    /// @param table The table.
    /// @return The query; empty when there is nothing to add for this dialect.
    [[nodiscard]] virtual std::string ColumnDetailsQuery([[maybe_unused]] std::string_view schema,
                                                         [[maybe_unused]] std::string_view table) const
    {
        return {};
    }

    /// @brief Builds a query that names the views that are dropped together with a table.
    /// @param schema The schema of the table; empty for the default one.
    /// @param table The table.
    /// @return The query, one name per row; empty when the dialect keeps the views of a dropped table.
    [[nodiscard]] virtual std::string DependentViewsQuery([[maybe_unused]] std::string_view schema,
                                                          [[maybe_unused]] std::string_view table) const
    {
        return {};
    }

    /// @brief The expression a backup reads a column with, where reading the column itself loses something.
    /// @param type The type of the column.
    /// @param quotedColumn The quoted column name.
    /// @return The expression; empty to read the column as it is.
    [[nodiscard]] virtual std::string LosslessColumnExpression([[maybe_unused]] SqlColumnTypeDefinition const& type,
                                                               [[maybe_unused]] std::string_view quotedColumn) const
    {
        return {};
    }

    /// @brief The expression a backup reads a column with whose values its type cannot represent (see
    /// @ref ForeignValuesCondition): as text that the database reads as the same value again.
    /// @param quotedColumn The quoted column name.
    /// @return The expression; empty where every value of a column has its type.
    [[nodiscard]] virtual std::string VerbatimColumnExpression([[maybe_unused]] std::string_view quotedColumn) const
    {
        return {};
    }

    /// @brief The condition for a row whose value in a column is none that the column's type stands for elsewhere: SQLite
    /// stores a text in an INTEGER column, PostgreSQL the date `infinity`.
    /// @param type The type of the column.
    /// @param quotedColumn The quoted column name.
    /// @return The condition; empty when there can be no such value.
    [[nodiscard]] virtual std::string ForeignValuesCondition([[maybe_unused]] SqlColumnTypeDefinition const& type,
                                                             [[maybe_unused]] std::string_view quotedColumn) const
    {
        return {};
    }

    /// @brief Whether a column of a type stores a value that its type does not represent (see
    /// @ref ForeignValuesCondition) when it is given as text.
    /// @param type The type of the column.
    /// @return Whether it does.
    [[nodiscard]] virtual bool AcceptsForeignValues([[maybe_unused]] SqlColumnTypeDefinition const& type) const noexcept
    {
        return false;
    }

    /// @brief Whether a decimal keeps all its digits in the database. SQLite stores one as a `double`.
    /// @return Whether it does.
    [[nodiscard]] virtual bool StoresExactDecimals() const noexcept
    {
        return true;
    }

    /// @brief How a FROM clause names a table to read the rows it holds itself, without those of tables that inherit
    /// from it.
    /// @param table The quoted table name.
    /// @return The reference; @p table where tables do not inherit.
    [[nodiscard]] virtual std::string OwnRowsReference(std::string_view table) const
    {
        return std::string { table };
    }

    /// @brief Builds a query that lists the tables that inherit from another one, for a backup.
    ///
    /// One row per pair: 1 the schema and 2 the name of the inheriting table, 3 the schema and 4 the name of the table
    /// it inherits from, 5 whether the first is a partition of the second (0/1).
    /// @return The query; empty where tables do not inherit.
    [[nodiscard]] virtual std::string InheritanceQuery() const
    {
        return {};
    }

    /// @brief Builds a query that lists what the tables of the database have that SqlSchema does not describe, for a
    /// backup, whose archive lacks it.
    ///
    /// One row per finding: 1 the schema (empty where the dialect has none), 2 the table, 3 a sentence about it.
    /// @return The query; empty when there is nothing to look for.
    [[nodiscard]] virtual std::string UndescribedPropertiesQuery() const
    {
        return {};
    }

    /// @brief Whether a column default draws from a sequence, which is an object of its own.
    /// @param expression The default as SQL text.
    /// @return Whether the default needs a sequence that the table does not bring itself.
    [[nodiscard]] virtual bool DefaultDrawsFromSequence([[maybe_unused]] std::string_view expression) const
    {
        return false;
    }

    /// @brief How this dialect writes a value that the others write otherwise, as a column default.
    /// @param value The value.
    /// @return The SQL text; empty when the dialect has no such value.
    [[nodiscard]] virtual std::string_view CommonDefaultLiteral([[maybe_unused]] CommonDefault value) const noexcept
    {
        return {};
    }

    /// @brief The default that gives a column what the database fills in by itself for a bound of a row's validity in a
    /// system-versioned table.
    /// @param isEnd Whether it is the bound until which the row is valid.
    /// @return The default as SQL text; empty for a dialect without such tables.
    [[nodiscard]] virtual std::string_view SystemPeriodDefault([[maybe_unused]] bool isEnd) const noexcept
    {
        return {};
    }

    /// @brief The schema that the tables of a schema of another database are restored into.
    /// @param schema The schema a backup archive names.
    /// @return The schema of this database; @p schema unless it cannot have one of that name.
    [[nodiscard]] virtual std::string_view RestoredSchemaName(std::string_view schema) const noexcept
    {
        return schema;
    }

    /// @brief Whether a table's sole primary key counts itself up when it is an `INTEGER`, whatever its declaration says,
    /// as the row number of SQLite does.
    /// @return Whether it does.
    [[nodiscard]] virtual bool IntegerPrimaryKeyCountsUp() const noexcept
    {
        return false;
    }

    /// @brief Builds the query for the schema that a name without one stands for on the connection.
    /// @return The query; empty where tables have no schemas.
    [[nodiscard]] virtual std::string CurrentSchemaQuery() const
    {
        return {};
    }

    /// @brief The statements that finish a column that counts itself up, after rows with given values were loaded.
    ///
    /// Without them PostgreSQL would count on from the first value and meet the loaded ones, and every database would give
    /// the values of rows that were deleted before the backup again.
    /// @param schema The schema of the table; empty for the default one.
    /// @param table The table.
    /// @param column The column.
    /// @param lastValue The last value the column had given where the rows come from, if that is known. The column counts
    /// on from it unless a loaded row has a later one.
    /// @return The statements; empty when the column does not count, or the database already counts on from the largest
    /// value.
    [[nodiscard]] virtual StringList FinishLoadingIdentityColumn(
        [[maybe_unused]] std::string_view schema,
        [[maybe_unused]] std::string_view table,
        [[maybe_unused]] SqlColumnDeclaration const& column,
        [[maybe_unused]] std::optional<std::int64_t> lastValue) const
    {
        return {};
    }

    /// @brief Builds the query for the last value that a column which counts itself up has given.
    /// @param schema The schema of the table; empty for the default one.
    /// @param table The table.
    /// @param column The column.
    /// @return The query, for one integer, which is NULL or has no row when no value was given yet or it cannot be read.
    [[nodiscard]] virtual std::string LastIdentityValueQuery(std::string_view schema,
                                                             std::string_view table,
                                                             std::string_view column) const = 0;

    /// @brief Whether a column can count itself up without being the whole primary key.
    /// @return `false` for SQLite, which counts its integer primary key only.
    [[nodiscard]] virtual bool SupportsIdentityColumns() const noexcept
    {
        return true;
    }

    /// @brief Whether two tables of a schema can each have an index of the same name.
    /// @return `true` for SQL Server, which names an index within its table.
    [[nodiscard]] virtual bool IndexNamesAreTableScoped() const noexcept
    {
        return false;
    }

    /// @brief Returns the SQL statement to execute after connect to make
    /// `schema` the connection-level default for unqualified DDL/DML.
    ///
    /// Returns an empty string when the DBMS has no session-level concept of a
    /// default schema (SQL Server, SQLite). Callers must skip emission for
    /// empty results. PostgreSQL implements this via `SET search_path TO ...`.
    ///
    /// The `schema` value is interpolated into the statement; callers must
    /// validate it (e.g. whitelist `[A-Za-z0-9_]`) before invoking.
    [[nodiscard]] virtual std::string SetDefaultSchemaStatement(std::string_view schema) const
    {
        (void) schema;
        return {};
    }

    /// @brief Returns a query that reads each column's default of @p table as the table declares it, for a
    /// dialect whose driver reports the default (@c COLUMN_DEF of @c SQLColumns) otherwise.
    ///
    /// The query yields one row per column: its name, then its default as SQL text (NULL for none).
    /// Only the SQLite dialect needs it: its driver strips the quotes off a string default.
    ///
    /// @param schema The schema (the attached database on SQLite), or empty.
    /// @param table The table.
    /// @return The query, or empty when @c COLUMN_DEF is the declared default already.
    [[nodiscard]] virtual std::string DeclaredColumnDefaultsQuery(std::string_view schema, std::string_view table) const
    {
        (void) schema;
        (void) table;
        return {};
    }

    /// @brief Tells how this dialect reads a name between square brackets.
    ///
    /// A name the caller passes as already quoted (see FormatTableReference()) is used as written only
    /// when the dialect reads it as the same quoted name: on a dialect without bracket quoting the
    /// brackets would be SQL.
    ///
    /// @return How a bracketed name is read; the base reads none.
    [[nodiscard]] virtual BracketIdentifiers BracketIdentifierQuoting() const noexcept
    {
        return BracketIdentifiers::None;
    }

    /// @brief Tells why @p expression is not accepted as a column default from an untrusted source.
    ///
    /// Restore applies the defaults a backup archive records; the text goes into a column definition of
    /// CREATE TABLE, so only the forms of this dialect's ColumnDefaultGrammar are accepted. The base
    /// accepts none.
    ///
    /// @param expression The default as SQL text.
    /// @return Why it is not accepted, or `std::nullopt` when it is.
    [[nodiscard]] virtual std::optional<std::string> ColumnDefaultProblem(std::string_view expression) const
    {
        (void) expression;
        return std::string { "this database takes no column default from a backup archive" };
    }

    /// @brief Returns the statements a restore session of kind @p session executes first.
    ///
    /// They set what the statements of a restore rely on: on PostgreSQL, in every session, that a backslash
    /// in a string literal is an ordinary character (`standard_conforming_strings`), whatever the server,
    /// database or role default is; on SQLite, in the sessions that create the schema and load the data, the
    /// settings that speed up a bulk load.
    ///
    /// @param session The kind of session.
    /// @param cacheSizeKB The page cache the session may use, in KiB; 0 leaves the database's default.
    ///                    Only SQLite takes it.
    /// @return The statements, in order; empty when the dialect needs none.
    [[nodiscard]] virtual StringList RestoreSessionStatements(RestoreSession session, std::size_t cacheSizeKB) const
    {
        (void) session;
        (void) cacheSizeKB;
        return {};
    }

    /// @brief Returns the statements a connection executes after connecting to realise @p settings.
    ///
    /// Only the SQLite dialect has these settings, and emits one @c PRAGMA per setting; every other
    /// dialect returns an empty list, which leaves the settings inert there.
    ///
    /// @param settings The connection's SQLite settings.
    /// @return The statements to execute, in order; empty when there is nothing to apply.
    [[nodiscard]] virtual StringList SqliteSettingsStatements(SqliteConnectionSettings const& settings) const
    {
        (void) settings;
        return {};
    }

    /// @brief Whether an open cursor of one connection keeps other connections from writing.
    ///
    /// SQLite locks the whole database file: another connection's write waits until the reader has closed its cursor.
    ///
    /// @return Whether rows have to be read completely before anything that may write is called.
    [[nodiscard]] virtual bool OpenCursorsBlockWriters() const noexcept
    {
        return false;
    }

    /// @brief Returns a query that tells whether the server rolled the whole transaction back because of an error.
    ///
    /// Asked after a statement failed inside a transaction. The driver may not know: that of SQL Server begins the
    /// next transaction by itself, so that the connection looks as if nothing had happened.
    ///
    /// @param error The error of the statement.
    /// @return A query for one integer, which is not 0 if the transaction is lost; empty where @p error never ends one.
    [[nodiscard]] virtual std::string_view LostTransactionQuery(SqlErrorInfo const& error) const noexcept
    {
        (void) error;
        return {};
    }

    /// @brief Returns a statement that opens a transaction on the database directly, bypassing the driver's
    /// own transaction bookkeeping.
    ///
    /// Used after a failed rollback. The defect it works around belongs to one driver, not to a DBMS: the
    /// SQLite ODBC driver keeps its own "in a transaction" flag, clears it only when a COMMIT or ROLLBACK
    /// succeeds, and opens its transaction lazily (an implicit BEGIN before the first statement after
    /// autocommit went off). When the database ended the transaction on its own (@c INSERT @c OR
    /// @c ROLLBACK, @c RAISE(ROLLBACK)), both COMMIT and ROLLBACK are refused, the flag stays set, and
    /// every later transaction on the connection gets no BEGIN and silently runs in autocommit mode.
    /// Executing this statement opens a real transaction, which the driver then ends with @c SQLEndTran,
    /// clearing its flag. The answer assumes that driver: on another driver for the same DBMS that
    /// follows the database's state, the statement fails ("cannot start a transaction within a
    /// transaction" once the driver opened its own) or opens a transaction that the following rollback
    /// ends - either way the connection is left in manual-commit mode or rolled back, never committed.
    ///
    /// Only a formatter that answers for itself returns a statement: this base class returns none, and
    /// the SQLite formatter returns one only as the SQLite formatter, not as the base of another dialect
    /// (a BEGIN on MySQL or MariaDB would implicitly commit). A derived dialect opts in by overriding.
    ///
    /// @return The statement; empty for a dialect whose driver needs no such resynchronisation.
    [[nodiscard]] virtual std::string_view ResyncEndedTransactionStatement() const noexcept
    {
        return {};
    }

    /// The statement ResyncEndedTransactionStatement() names for @p serverType, or none for a server type
    /// without a formatter (MySQL, an unrecognised server).
    /// @param serverType The connection's server type.
    /// @return The statement, or empty.
    [[nodiscard]] static std::string_view ResyncEndedTransactionStatementFor(SqlServerType serverType) noexcept
    {
        auto const* formatter = Get(serverType);
        return formatter ? formatter->ResyncEndedTransactionStatement() : std::string_view {};
    }

    /// @brief Returns the dialect-specific handler used by `SqlScopedLock` to
    /// acquire and release named cross-process advisory locks.
    ///
    /// The returned reference is to a process-singleton, valid for the lifetime
    /// of the program. Each backend implements its own primitive — SQL Server
    /// uses `sp_getapplock`, PostgreSQL uses `pg_advisory_lock`, SQLite uses
    /// a lock table — and the implementation lives in the backend's formatter
    /// translation unit, so adding a new dialect only touches that unit and
    /// `SqlScopedLock` itself stays dialect-agnostic.
    [[nodiscard]] virtual SqlAdvisoryLockHandler const& AdvisoryLockOps() const = 0;

    /// Returns the dialect's transient-error classifier, used by @c SqlRetryPolicy to decide
    /// whether a failed statement is worth another attempt.
    ///
    /// Routing the classification through the formatter is what keeps per-DBMS error-code
    /// knowledge out of business logic — the same reason @ref AdvisoryLockOps() exists.
    [[nodiscard]] virtual SqlRetryClassifier const& RetryOps() const noexcept = 0;

    /// @brief Whether the dialect resolves table and column names without regard to case, even
    /// when they are quoted — so a declared `ITEM_NAME` names the live column `Item_Name`.
    ///
    /// Defaults to `false`. SQLite returns `true`. SQL Server returns `true` as well, which assumes
    /// a case-insensitive database collation (the default); it is not probed per database.
    /// PostgreSQL keeps quoted identifiers case-sensitive and returns `false`.
    ///
    /// New hooks are appended at the end of the class: that keeps the slots of the earlier ones for
    /// callers, but a subclass outside this library must still be rebuilt.
    ///
    /// @return `true` if identifiers differing only in ASCII letter case name the same object.
    [[nodiscard]] virtual bool IdentifiersAreCaseInsensitive() const noexcept
    {
        return false;
    }

    /// @brief Whether the dialect has schemas that tables can be created in.
    ///
    /// Defaults to `true`. SQLite returns `false`: it has no schemas, only attached databases.
    ///
    /// @return `true` if a table can be created in a named schema.
    [[nodiscard]] virtual bool SupportsSchemas() const noexcept
    {
        return true;
    }

    /// @brief Returns the statement that creates @p schema unless it already exists.
    ///
    /// Returns an empty string when the dialect has no schemas (see @ref SupportsSchemas()).
    ///
    /// @param schema The schema to create.
    /// @return The statement to execute, or an empty string when there is nothing to execute.
    [[nodiscard]] virtual std::string CreateSchemaIfNotExists(std::string_view schema) const
    {
        (void) schema;
        return {};
    }

    /// @brief Returns the statement that makes the session report affected-row counts again.
    ///
    /// Defaults to an empty string, meaning the dialect always reports them. SQL Server returns
    /// `SET NOCOUNT OFF`: under `NOCOUNT ON` the driver may report 0 rows for a statement that
    /// changed rows. The setting stays in effect for the session after the statement ran.
    ///
    /// @return The statement to execute, or an empty string when there is nothing to execute.
    [[nodiscard]] virtual std::string_view ReportRowCountsStatement() const noexcept
    {
        return {};
    }

    /// @brief A query estimating a table's row count from the catalog's statistics, without reading the
    /// table. It takes two parameters, the schema name and then the table name, and yields one integer.
    ///
    /// @return The query, or empty when the dialect keeps no such statistics; callers then count with
    ///         `SELECT COUNT(*)`, which reads the whole table.
    [[nodiscard]] virtual std::string_view TableRowCountEstimateQuery() const noexcept
    {
        return {};
    }

    /// @brief Whether the dialect has a native GUID/UUID column type (as opposed to storing GUIDs as text).
    ///
    /// Defaults to `false`. SQL Server (`UNIQUEIDENTIFIER`) and PostgreSQL (`UUID`) return `true`.
    ///
    /// @return `true` if GUID columns are stored in a dedicated binary type.
    [[nodiscard]] virtual bool HasNativeGuidType() const noexcept
    {
        return false;
    }

    /// @brief Whether comparing a fixed-width CHAR(n) column pads the shorter operand with spaces.
    ///
    /// Defaults to `true`. SQLite returns `false`: it stores CHAR(n) as plain text and compares it verbatim.
    ///
    /// @return `true` if trailing spaces of CHAR(n) values are insignificant in comparisons.
    [[nodiscard]] virtual bool ComparesFixedCharWithPadSemantics() const noexcept
    {
        return true;
    }

    /// @brief Returns the name under which the dialect stores an unquoted identifier.
    ///
    /// Defaults to returning @p identifier unchanged. PostgreSQL folds unquoted identifiers to
    /// lower case and returns the ASCII-lower-cased name.
    ///
    /// @param identifier The identifier as written without quotes.
    /// @return The identifier as the catalog stores it.
    [[nodiscard]] virtual std::string FoldUnquotedIdentifier(std::string_view identifier) const
    {
        return std::string(identifier);
    }

    /// @brief Whether the driver's parameter status array names exactly the parameter sets that
    /// failed when a batch (parameter array) execution fails.
    ///
    /// Defaults to `false`. SQL Server returns `true`: ODBC Driver 18 executes every parameter set and
    /// marks only the failing ones `SQL_PARAM_ERROR`. PostgreSQL's psqlodbc marks every parameter set
    /// of a failed array `SQL_PARAM_ERROR`, and the SQLite ODBC driver does not fill the array at all,
    /// so their failing rows are found by bisection instead.
    ///
    /// @return `true` if the rows marked `SQL_PARAM_ERROR` may be trusted to be the failing ones.
    [[nodiscard]] virtual bool ParameterStatusIdentifiesFailedRows() const noexcept
    {
        return false;
    }

    /// @brief Whether a bulk load should commit periodically rather than hold all its rows in one
    /// transaction.
    ///
    /// Defaults to `false`. SQLite returns `true`: its write-ahead log grows with the open
    /// transaction, so a restore commits every `RestoreSettings::maxRowsPerCommit` rows of a chunk.
    ///
    /// @return `true` if a bulk load bounds the rows per transaction.
    [[nodiscard]] virtual bool BoundsBulkLoadTransactionSize() const noexcept
    {
        return false;
    }

    /// @brief Whether the driver converts an @c int8_t bound as @c SQL_C_STINYINT and a @c uint32_t bound as
    /// @c SQL_C_ULONG over the type's full range.
    ///
    /// Defaults to `true`. SQLite returns `false`: its driver stores an @c SQL_C_STINYINT -1 as 255 and an
    /// @c SQL_C_ULONG above @c INT32_MAX as a negative number, and reads such a value back as @c INT32_MAX.
    /// The binders of those two types then stage each value through a wider C type.
    ///
    /// @return `true` if those C types round-trip their full range on this backend.
    [[nodiscard]] virtual bool ConvertsNarrowIntegerCTypes() const noexcept
    {
        return true;
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// @brief Returns the connection-string attributes the driver needs to realise @p settings, which it
    /// reads only when connecting.
    ///
    /// A connection merges each one into its connection string unless the string names that attribute
    /// already. Every dialect but SQLite returns none. The SQLite ODBC driver waits on a locked database
    /// through its own busy handler, with the @c Timeout attribute's limit (default 100000 ms), and keeps it
    /// installed whatever @c PRAGMA @c busy_timeout says; a @c Timeout below 1 means 1000000 ms to it.
    ///
    /// @param settings The connection's SQLite settings.
    /// @return The attributes by upper-case key; empty when the driver needs none.
    [[nodiscard]] virtual SqlConnectionStringMap DriverConnectionAttributes(SqliteConnectionSettings const& settings) const
    {
        (void) settings;
        return {};
    }
#endif

    /// @brief Whether the driver reports a cell whose stored value its declared column type cannot convert
    /// (text in an INTEGER or DATE column) as NULL when the cell is read as that type.
    ///
    /// Defaults to `false`. SQLite returns `true`: its columns' types are declarations only, and its driver
    /// answers such a typed read with @c SQL_NULL_DATA, so a SqlVariant reads the cell again as text.
    /// @return `true` if a typed read's NULL may hide a value of another type.
    [[nodiscard]] virtual bool ReportsUnconvertibleCellsAsNull() const noexcept
    {
        return false;
    }

    /// @brief Whether the driver may report a boolean true as -1.
    ///
    /// Defaults to `false`. PostgreSQL returns `true`: psqlODBC with the connection option `TrueIsMinus1=1` reports a
    /// boolean true as -1 (through @c SQL_C_BIT the byte 0xFF), so a @c bool read there takes -1 as @c true.
    /// @return `true` if -1 is a form of a boolean true on this backend.
    [[nodiscard]] virtual bool BooleanTrueMayBeMinusOne() const noexcept
    {
        return false;
    }

    /// @brief The type a column gets when it is created from @p column, as @ref ColumnType() spells it.
    ///
    /// Defaults to `ColumnType(column.type)`. SQLite and PostgreSQL give a column that counts itself up an integer type
    /// of their own choice, whatever type is declared.
    /// @param column The declaration.
    /// @return The type as SQL text.
    [[nodiscard]] virtual std::string CreatedColumnType(SqlColumnDeclaration const& column) const
    {
        return ColumnType(column.type);
    }

    /// @brief The type of an existing column, as @ref ColumnType() spells it, for a comparison with
    /// @ref CreatedColumnType().
    ///
    /// Defaults to `ColumnType(type)`. SQLite keeps the text a column was declared with, which tells more than the
    /// type its drivers report (they describe `CHAR(5)` and `VARCHAR(5)` alike), and returns that text in upper case.
    /// @param type The type SqlSchema reports.
    /// @param dialectTypeName The type name the catalog reports (SqlSchema::Column::dialectDependantTypeString).
    /// @return The type as SQL text.
    [[nodiscard]] virtual std::string ExistingColumnType(SqlColumnTypeDefinition const& type,
                                                         [[maybe_unused]] std::string_view dialectTypeName) const
    {
        return ColumnType(type);
    }

    /// @brief The type to declare a column with so that it becomes like an existing one.
    ///
    /// Defaults to @p type. SQLite reads it from the text the column was declared with, for the types its drivers
    /// report as another one (see @ref ExistingColumnType()).
    /// @param type The type SqlSchema reports.
    /// @param dialectTypeName The type name the catalog reports (SqlSchema::Column::dialectDependantTypeString).
    /// @return The type.
    [[nodiscard]] virtual SqlColumnTypeDefinition ExistingColumnDefinition(
        SqlColumnTypeDefinition const& type, [[maybe_unused]] std::string_view dialectTypeName) const
    {
        return type;
    }

    /// @brief Whether a foreign key can have the action SqlForeignKeyAction::Restrict.
    ///
    /// Defaults to `true`. SQL Server returns `false`: a key declared with it gets no action.
    /// @return `true` if the dialect has `RESTRICT`.
    [[nodiscard]] virtual bool SupportsForeignKeyRestrict() const noexcept
    {
        return true;
    }

    /// The name of the index AddIndex creates on @p column: `<table>_<column>_index`, prefixed with
    /// `<schema>_` when a schema is given. The part before `_index` is shortened as by @ref ShortenName when the name
    /// is longer than @ref MaxConstraintNameLength : PostgreSQL cuts such a name, and two of them can end up equal.
    /// @param schema The schema, or empty.
    /// @param table The table.
    /// @param column The indexed column.
    /// @return The unquoted index name.
    [[nodiscard]] static std::string IndexName(std::string_view schema, std::string_view table, std::string_view column);

    /// Formats a table name with optional schema prefix.
    /// @param schema The schema, or empty.
    /// @param table The table.
    /// @return The quoted name.
    static std::string FormatTableName(std::string_view schema, std::string_view table);

    /// @brief Whether @p type is one for text.
    /// @param type The column type.
    /// @return True for CHAR, NCHAR, VARCHAR, NVARCHAR and TEXT.
    [[nodiscard]] static constexpr bool IsCharacterType(SqlColumnTypeDefinition const& type) noexcept
    {
        using namespace SqlColumnTypeDefinitions;
        return std::holds_alternative<Char>(type) || std::holds_alternative<NChar>(type)
               || std::holds_alternative<Varchar>(type) || std::holds_alternative<NVarchar>(type)
               || std::holds_alternative<Text>(type);
    }

    /// @brief Whether @p type is one for numbers.
    /// @param type The column type.
    /// @return True for the integers, DECIMAL and REAL, but not for BOOL.
    [[nodiscard]] static constexpr bool IsNumericType(SqlColumnTypeDefinition const& type) noexcept
    {
        using namespace SqlColumnTypeDefinitions;
        return std::visit(
            []<typename T>(T const&) { return detail::OneOf<T, Bigint, Decimal, Integer, Real, Smallint, Tinyint>; }, type);
    }

    /// @brief Returns a query that fails in a transaction which the server will not commit any more.
    ///
    /// PostgreSQL refuses every statement after one that failed, and answers a commit by rolling back. Its driver hides
    /// that behind a savepoint for each statement, unless its @c Protocol option says otherwise.
    /// @return A query for one integer; empty where a failed statement leaves the transaction as it is.
    [[nodiscard]] virtual std::string_view AbortedTransactionProbe() const noexcept
    {
        return {};
    }

    /// @brief Tells whether an error says that the transaction can only be rolled back (see AbortedTransactionProbe()).
    /// @param error The error of the probe.
    /// @return True for that error.
    [[nodiscard]] virtual bool IsAbortedTransactionError([[maybe_unused]] SqlErrorInfo const& error) const noexcept
    {
        return false;
    }

    /// @brief Returns the statements for a savepoint, which an SqlTransaction within another one is made of.
    /// @param action What to do.
    /// @param name The name of the savepoint: letters, digits and underscores.
    /// @return The statements, in order; the default implementation writes those of standard SQL.
    [[nodiscard]] virtual StringList SavepointStatements(SqlSavepointAction action, std::string_view name) const
    {
        return StandardSavepointStatements(action, name);
    }

    /// @brief The statements of standard SQL for a savepoint, also for a server without a formatter.
    /// @param action What to do.
    /// @param name The name of the savepoint: letters, digits and underscores.
    /// @return The statements, in order.
    [[nodiscard]] static StringList StandardSavepointStatements(SqlSavepointAction action, std::string_view name)
    {
        switch (action)
        {
            case SqlSavepointAction::Set:
                return { std::format("SAVEPOINT {}", name) };
            case SqlSavepointAction::Release:
                return { std::format("RELEASE SAVEPOINT {}", name) };
            case SqlSavepointAction::Rollback:
                return { std::format("ROLLBACK TO SAVEPOINT {}", name), std::format("RELEASE SAVEPOINT {}", name) };
        }
        return {};
    }

    /// @brief The schema that unqualified names usually lead to.
    /// @return The name; empty when the dialect has no schemas.
    [[nodiscard]] virtual std::string_view DefaultSchemaName() const noexcept
    {
        return {};
    }

    /// @brief Returns a query that counts the schemas of a name.
    /// @param schema The name.
    /// @return The query; empty when the dialect has no schemas that a connection can choose
    /// (see SetDefaultSchemaStatement()).
    [[nodiscard]] virtual std::string SchemaExistsQuery([[maybe_unused]] std::string_view schema) const
    {
        return {};
    }

    /// @brief Returns a query for the virtual tables of a database and the tables these keep their data in.
    /// @param schema The schema; empty for the default one.
    /// @return A query for the name of each, and 1 for a virtual table or 0 for a table behind one; empty when the
    /// dialect has none.
    [[nodiscard]] virtual std::string VirtualTablesQuery([[maybe_unused]] std::string_view schema) const
    {
        return {};
    }

    /// @brief Whether a floating-point column holds NaN. SQLite stores it as NULL.
    /// @return Whether it does, or refuses one.
    [[nodiscard]] virtual bool KeepsNotANumber() const noexcept
    {
        return true;
    }

    /// @brief Whether an existing column has the type that CREATE TABLE gives a declared one.
    /// @param created The type of the declared column (see CreatedColumnType()).
    /// @param existing The type of the existing column.
    /// @param dialectTypeName Its type as the catalog spells it.
    /// @return Whether both are the same type.
    [[nodiscard]] virtual bool IsSameColumnType(std::string_view created,
                                                SqlColumnTypeDefinition const& existing,
                                                std::string_view dialectTypeName) const
    {
        return IsSpelledLike(created, existing, dialectTypeName);
    }

    /// @brief Whether a column of a primary key can be dropped, which then drops the whole key.
    /// @return False where such a column cannot be dropped.
    [[nodiscard]] virtual bool DropColumnDropsPrimaryKey() const noexcept
    {
        return false;
    }

    /// @brief Whether the foreign keys that refer to a table stay when it is dropped.
    /// @return False where the table cannot be dropped before them, or they go with it.
    [[nodiscard]] virtual bool DropTableKeepsReferences() const noexcept
    {
        return false;
    }

  protected:
    /// @param quotedTable The quoted table.
    /// @param column The name of the column.
    /// @return Both, with a dot in between.
    [[nodiscard]] static std::string WithColumn(std::string quotedTable, std::string_view column)
    {
        quotedTable += '.';
        AppendQuotedIdentifier(quotedTable, column);
        return quotedTable;
    }

    /// Whether the text of a type is that of an existing column, except for spaces. See IsSameColumnType().
    /// @param created The text.
    /// @param existing The type of the existing column.
    /// @param dialectTypeName Its type as the catalog spells it.
    /// @return Whether it is.
    [[nodiscard]] bool IsSpelledLike(std::string_view created,
                                     SqlColumnTypeDefinition const& existing,
                                     std::string_view dialectTypeName) const;

    /// Formats a table name for a FROM, INSERT, UPDATE or DELETE clause.
    ///
    /// A name that is already a complete quoted identifier, or a dot-separated chain of them (what
    /// QualifiedTableName() returns: `"s"."t"`, `[s].[t]`), is used as it is. Anything else is quoted
    /// as one identifier, so that a name holding a quote cannot end it early, even one that merely
    /// starts with a quote character. A bracketed part counts as quoted only as @p brackets reads it; where
    /// `[...]` ends at the first `]` (SQLite), it goes in as the same name in double quotes, as that
    /// dialect's ODBC driver does not read brackets as quotes.
    /// @param table The table name, plain or already quoted.
    /// @param brackets How the dialect reads a bracketed name (see BracketIdentifierQuoting()).
    /// @return The table name as it goes into the statement.
    static std::string FormatTableReference(std::string_view table, BracketIdentifiers brackets);

    /// The most rows a statement can ask for or skip: every database takes a signed 64-bit number.
    static constexpr std::size_t MaxRowCount = static_cast<std::size_t>((std::numeric_limits<std::int64_t>::max)());

    /// @brief Limits a number of rows to what the databases accept.
    /// @param count The number of rows.
    /// @return @p count, or @ref MaxRowCount when it is greater.
    [[nodiscard]] static constexpr std::size_t ClampRowCount(std::size_t count) noexcept
    {
        return count > MaxRowCount ? MaxRowCount : count;
    }

    /// @brief Counts the columns of a select list.
    /// @param fields The select list as SQL text.
    /// @return The number of columns, or nothing when a `*` stands for an unknown number of them.
    [[nodiscard]] static std::optional<std::size_t> CountSelectedColumns(std::string_view fields) noexcept;

    /// Quotes @p name as a SQL Server identifier: between brackets, with every closing bracket it holds doubled.
    /// @param name The identifier.
    /// @return The bracket-quoted identifier.
    static std::string QuoteBracketIdentifier(std::string_view name);

    /// Appends @p name to @p out as QuoteBracketIdentifier() would return it, without building a temporary.
    /// @param out The string the quoted identifier is appended to.
    /// @param name The identifier.
    static void AppendBracketQuotedIdentifier(std::string& out, std::string_view name);

    /// Tells why @p expression is not one of the forms @p grammar describes (see ColumnDefaultGrammar).
    /// @param expression The default as SQL text.
    /// @param grammar The dialect's forms.
    /// @return Why it is not accepted, or `std::nullopt` when it is.
    [[nodiscard]] static std::optional<std::string> ColumnDefaultProblemIn(std::string_view expression,
                                                                           ColumnDefaultGrammar const& grammar);

    /// Doubles every @p quote in @p text, so @p text can be embedded between two such quotes.
    /// @param text The text to embed.
    /// @param quote The quote character that delimits the embedded text.
    /// @return @p text with each @p quote doubled.
    static std::string DoubleQuoteCharacter(std::string_view text, char quote);
};

} // namespace Lightweight
