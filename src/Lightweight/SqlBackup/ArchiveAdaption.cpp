// SPDX-License-Identifier: Apache-2.0

#include "../AsciiCase.hpp"
#include "../DataBinder/SqlDynamicNumeric.hpp"
#include "../DataBinder/UnicodeConverter.hpp"
#include "../SqlColumnText.hpp"
#include "../SqlError.hpp"
#include "../Utils.hpp"
#include "ArchiveAdaption.hpp"
#include "Common.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <variant>

namespace Lightweight::SqlBackup::detail
{

using namespace SqlColumnTypeDefinitions;

bool IsReadVerbatim(SqlQueryFormatter const& formatter, SqlSchema::Column const& column)
{
    if (column.holdsForeignValues)
        return true;
    auto const expression = formatter.LosslessColumnExpression(column.type, "c");
    return !expression.empty() && expression == formatter.VerbatimColumnExpression("c");
}

std::string SourceTableReference(SqlQueryFormatter const& formatter, SqlSchema::Table const& table)
{
    auto name = FormatTableName(table.schema, table.name);
    return table.hasInheritingTables ? formatter.OwnRowsReference(name) : name;
}

namespace
{
    void Warn(ProgressManager& progress, std::string tableName, std::string message)
    {
        progress.Update({ .state = Progress::State::Warning,
                          .tableName = std::move(tableName),
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = std::move(message) });
    }

    /// A table by its schema and name.
    using TableKey = std::pair<std::string, std::string>;

    /// That a table inherits from another one.
    struct Inheritance
    {
        TableKey child;
        TableKey parent;
        bool isPartition = false;
    };

    std::vector<Inheritance> ReadInheritance(SqlStatement& stmt, SqlQueryFormatter const& formatter)
    {
        auto result = std::vector<Inheritance> {};
        auto const query = formatter.InheritanceQuery();
        if (query.empty())
            return result;
        auto cursor = stmt.ExecuteDirect(query);
        while (cursor.FetchRow())
        {
            auto child = TableKey {};
            child.first = Lightweight::detail::GetTextColumn(cursor, 1);
            child.second = Lightweight::detail::GetTextColumn(cursor, 2);
            auto parent = TableKey {};
            parent.first = Lightweight::detail::GetTextColumn(cursor, 3);
            parent.second = Lightweight::detail::GetTextColumn(cursor, 4);
            result.push_back(Inheritance {
                .child = std::move(child), .parent = std::move(parent), .isPartition = cursor.GetColumn<int>(5) != 0 });
        }
        return result;
    }

    /// Drops the partitions of the tables that are backed up, and has the rows of inheriting tables left to those.
    void SeparateInheritingTables(std::vector<Inheritance> const& inheritance,
                                  SqlSchema::TableList& tables,
                                  ProgressManager& progress)
    {
        if (inheritance.empty())
            return;
        auto const keyOf = [](SqlSchema::Table const& table) {
            return TableKey { table.schema, table.name };
        };
        auto keys = std::set<TableKey> {};
        for (auto const& table: tables)
            keys.insert(keyOf(table));

        auto partitionOf = std::map<TableKey, TableKey> {};
        auto parents = std::set<TableKey> {};
        for (auto const& [child, parent, isPartition]: inheritance)
        {
            if (isPartition)
                partitionOf.emplace(child, parent);
            else
                parents.insert(parent);
        }
        for (auto& table: tables)
            table.hasInheritingTables = parents.contains(keyOf(table));

        // A partition of a partition belongs to the table on top that is backed up.
        auto const backedUpOwner = [&](TableKey const& table) -> std::optional<TableKey> {
            for (auto owner = partitionOf.find(table); owner != partitionOf.end(); owner = partitionOf.find(owner->second))
                if (keys.contains(owner->second))
                    return owner->second;
            return std::nullopt;
        };
        std::erase_if(tables, [&](SqlSchema::Table const& table) {
            auto const owner = backedUpOwner(keyOf(table));
            if (owner)
                Warn(progress,
                     owner->second,
                     std::format("Not in the archive as it is in the database: the table is partitioned, which its restored "
                                 "copy is not; the rows of the partition {} are archived with the table",
                                 QuotedName(table.name)));
            return owner.has_value();
        });
        for (auto& table: tables)
            std::erase_if(table.foreignKeys, [&](SqlSchema::ForeignKeyConstraint const& foreignKey) {
                auto const& referenced = foreignKey.primaryKey.table;
                auto const refersToPartition = backedUpOwner({ referenced.schema, referenced.table }).has_value();
                if (refersToPartition)
                    table.undescribed.push_back(
                        std::format("the foreign key \"{}\" refers to the partition {} and is left out",
                                    foreignKey.name,
                                    QuotedName(referenced.table)));
                return refersToPartition;
            });
    }

    void NoteUndescribedProperties(SqlStatement& stmt, SqlQueryFormatter const& formatter, SqlSchema::TableList& tables)
    {
        auto const query = formatter.UndescribedPropertiesQuery();
        if (query.empty())
            return;
        auto findings = std::map<TableKey, std::vector<std::string>> {};
        {
            auto cursor = stmt.ExecuteDirect(query);
            while (cursor.FetchRow())
            {
                auto schema = Lightweight::detail::GetTextColumn(cursor, 1);
                auto table = Lightweight::detail::GetTextColumn(cursor, 2);
                findings[{ std::move(schema), std::move(table) }].push_back(Lightweight::detail::GetTextColumn(cursor, 3));
            }
        }
        for (auto& table: tables)
        {
            auto const found = findings.find({ formatter.SupportsSchemas() ? table.schema : std::string {}, table.name });
            if (found != findings.end())
                table.undescribed.insert(table.undescribed.end(), found->second.begin(), found->second.end());
        }
    }

    void AdaptDefaultsToArchive(SqlQueryFormatter const& formatter, SqlSchema::Table& table)
    {
        for (auto& column: table.columns)
        {
            if (formatter.DefaultDrawsFromSequence(column.defaultValue))
            {
                // That a column counts itself up is archived; the sequence it brings itself is part of that.
                if (!column.isAutoIncrement && !column.identity)
                    table.undescribed.push_back(
                        std::format("the column \"{}\" loses its default, {}, as sequences are not archived",
                                    column.name,
                                    column.defaultValue));
                column.defaultValue.clear();
            }
            if (column.systemPeriod == SqlSchema::SystemPeriod::None)
                continue;
            if (column.defaultValue.empty())
                column.defaultValue = formatter.SystemPeriodDefault(column.systemPeriod == SqlSchema::SystemPeriod::RowEnd);
            table.undescribed.push_back(std::format("the column \"{}\" is filled in by the system versioning of the table, "
                                                    "but by a default in its restored copy",
                                                    column.name));
        }
    }
} // namespace

void AdaptTablesToArchive(SqlStatement& stmt, SqlSchema::TableList& tables, ProgressManager& progress)
{
    auto const& formatter = stmt.Connection().QueryFormatter();
    SeparateInheritingTables(ReadInheritance(stmt, formatter), tables, progress);
    for (auto& table: tables)
        AdaptDefaultsToArchive(formatter, table);
    try
    {
        NoteUndescribedProperties(stmt, formatter, tables);
    }
    catch (SqlException const& error)
    {
        // It is about the warnings only.
        Warn(progress,
             {},
             std::format("Cannot find out what the tables have that is not archived: {}", EscapedName(error.what())));
    }
}

void FindForeignValues(SqlStatement& stmt, SqlSchema::TableList& tables, ProgressManager& progress)
{
    auto const& formatter = stmt.Connection().QueryFormatter();
    for (auto& table: tables)
    {
        auto candidates = std::vector<SqlSchema::Column*> {};
        auto expressions = std::string {};
        for (auto& column: table.columns)
        {
            auto const condition =
                formatter.ForeignValuesCondition(column.type, SqlQueryFormatter::QuoteIdentifier(column.name));
            if (condition.empty())
                continue;
            expressions += std::format("{}MAX(CASE WHEN {} THEN 1 ELSE 0 END)", candidates.empty() ? "" : ", ", condition);
            candidates.push_back(&column);
        }
        if (candidates.empty())
            continue;
        try
        {
            auto cursor =
                stmt.ExecuteDirect(std::format("SELECT {} FROM {}", expressions, SourceTableReference(formatter, table)));
            if (!cursor.FetchRow())
                continue;
            for (auto const index: std::views::iota(std::size_t { 0 }, candidates.size()))
                candidates[index]->holdsForeignValues =
                    cursor.GetNullableColumn<int>(static_cast<SqlColumnIndex>(index + 1)).value_or(0) != 0;
        }
        catch (SqlException const& error)
        {
            Warn(progress,
                 table.name,
                 std::format("Cannot check the table for values its column types cannot represent: {}",
                             EscapedName(error.what())));
        }
        for (auto const* column: candidates)
            if (column->holdsForeignValues && SqlQueryFormatter::IsCharacterType(column->type))
                Warn(progress,
                     table.name,
                     std::format("The column {} holds binary values, which are archived as text", QuotedName(column->name)));
    }
}

namespace
{
    /// Finds where a character outside of quotes and parentheses satisfies a condition.
    /// @param text The SQL text.
    /// @param matches Called with the rest of the text from each such character on.
    /// @return The offset; npos if there is none.
    template <typename Matches>
    std::size_t FindOutermost(std::string_view text, Matches matches)
    {
        auto depth = 0;
        auto quote = '\0';
        for (auto const position: std::views::iota(std::size_t { 0 }, text.size()))
        {
            auto const c = text[position];
            if (quote != '\0')
            {
                if (c == quote)
                    quote = '\0'; // A doubled quote ends one text and starts the next.
                continue;
            }
            if (c == ')')
                --depth;
            if (depth == 0 && matches(text.substr(position)))
                return position;
            if (c == '\'' || c == '"')
                quote = c;
            else if (c == '(')
                ++depth;
        }
        return std::string_view::npos;
    }

    /// Takes the parentheses around a value off, and the casts after it, which PostgreSQL adds to each.
    std::string_view BareValue(std::string_view expression)
    {
        while (true)
        {
            auto const before = expression;
            expression = Lightweight::detail::TrimAsciiWhitespace(expression);
            if (expression.starts_with('('))
            {
                auto const close = FindOutermost(expression, [](std::string_view rest) { return rest.starts_with(')'); });
                if (close == expression.size() - 1)
                    expression = expression.substr(1, expression.size() - 2);
            }
            auto const cast = FindOutermost(expression, [](std::string_view rest) { return rest.starts_with("::"); });
            expression = expression.substr(0, cast);
            if (expression == before)
                return expression;
        }
    }

    /// Spellings of the common defaults, in lower case and without spaces.
    constexpr auto CommonDefaultSpellings = std::to_array<std::pair<std::string_view, CommonDefault>>({
        { "current_timestamp", CommonDefault::CurrentTimestamp },
        { "localtimestamp", CommonDefault::CurrentTimestamp },
        { "now()", CommonDefault::CurrentTimestamp },
        { "'now'", CommonDefault::CurrentTimestamp },
        { "clock_timestamp()", CommonDefault::CurrentTimestamp },
        { "statement_timestamp()", CommonDefault::CurrentTimestamp },
        { "transaction_timestamp()", CommonDefault::CurrentTimestamp },
        { "getdate()", CommonDefault::CurrentTimestamp },
        { "sysdatetime()", CommonDefault::CurrentTimestamp },
        { "sysdatetimeoffset()", CommonDefault::CurrentTimestamp },
        { "datetime('now','localtime')", CommonDefault::CurrentTimestamp },
        { "getutcdate()", CommonDefault::CurrentUtcTimestamp },
        { "sysutcdatetime()", CommonDefault::CurrentUtcTimestamp },
        { "timezone('utc'::text,now())", CommonDefault::CurrentUtcTimestamp },
        { "now()attimezone'utc'", CommonDefault::CurrentUtcTimestamp },
        { "current_timestampattimezone'utc'", CommonDefault::CurrentUtcTimestamp },
        { "datetime('now')", CommonDefault::CurrentUtcTimestamp },
        { "current_date", CommonDefault::CurrentDate },
        { "date('now')", CommonDefault::CurrentDate },
        { "convert(date,getdate())", CommonDefault::CurrentDate },
        { "convert([date],getdate())", CommonDefault::CurrentDate },
        { "current_time", CommonDefault::CurrentTime },
        { "localtime", CommonDefault::CurrentTime },
        { "time('now')", CommonDefault::CurrentTime },
        { "convert(time,getdate())", CommonDefault::CurrentTime },
        { "convert([time],getdate())", CommonDefault::CurrentTime },
        { "gen_random_uuid()", CommonDefault::NewUuid },
        { "uuid_generate_v4()", CommonDefault::NewUuid },
        { "newid()", CommonDefault::NewUuid },
        { "newsequentialid()", CommonDefault::NewUuid },
    });

    std::optional<CommonDefault> FindCommonDefault(std::string_view value, SqlColumnTypeDefinition const& type)
    {
        auto spelling = Lightweight::detail::ToAsciiLower(value);
        std::erase(spelling, ' ');
        // current_timestamp(3)
        if (auto const precision = spelling.find('('); precision != std::string::npos && spelling.starts_with("current_"))
            spelling.erase(precision, spelling.find(')') - precision + 1);
        for (auto const& [known, meaning]: CommonDefaultSpellings)
        {
            if (known != spelling)
                continue;
            // The column takes its part of the clock.
            auto const isClock = meaning == CommonDefault::CurrentTimestamp || meaning == CommonDefault::CurrentUtcTimestamp;
            if (isClock && std::holds_alternative<Date>(type))
                return CommonDefault::CurrentDate;
            if (isClock && std::holds_alternative<Time>(type))
                return CommonDefault::CurrentTime;
            return meaning;
        }
        return std::nullopt;
    }

    std::optional<bool> ParseBoolean(std::string_view value)
    {
        constexpr auto Spellings = std::to_array<std::pair<std::string_view, bool>>({
            { "1", true },
            { "true", true },
            { "'t'", true },
            { "'true'", true },
            { "'1'", true },
            { "0", false },
            { "false", false },
            { "'f'", false },
            { "'false'", false },
            { "'0'", false },
        });
        auto const lower = Lightweight::detail::ToAsciiLower(value);
        for (auto const& [spelling, meaning]: Spellings)
            if (spelling == lower)
                return meaning;
        return std::nullopt;
    }

    /// Writes a string literal as the target reads it.
    std::string TranslateStringLiteral(SqlQueryFormatter const& target, std::string_view value)
    {
        auto literal = std::string { value };
        if (literal.size() >= 2 && literal.front() == '"' && literal.back() == '"' && target.ColumnDefaultProblem(literal))
        {
            // The legacy form of SQLite.
            auto text = std::string {};
            for (auto const quote = literal.substr(1, literal.size() - 2); auto const c: quote)
                if (c != '"' || text.empty() || text.back() != '"')
                    text += c;
            literal = target.StringLiteral(text);
        }
        auto const isPrefixed = literal.size() >= 3 && literal[1] == '\'' && literal.back() == '\''
                                && std::string_view { "NnBb" }.contains(literal.front());
        if (isPrefixed && target.ColumnDefaultProblem(literal))
            literal.erase(0, 1);
        if (literal.starts_with('\'') && !Lightweight::detail::IsAscii(literal) && target.DistinguishesNarrowAndWideText())
            literal.insert(literal.begin(), 'N');
        return literal;
    }
} // namespace

std::string TranslateColumnDefault(SqlQueryFormatter const& target,
                                   SqlColumnTypeDefinition const& type,
                                   std::string_view expression)
{
    auto const value = BareValue(expression);
    if (value.empty())
        return std::string { expression };
    if (std::holds_alternative<Bool>(type))
        if (auto const boolean = ParseBoolean(value))
            return std::string { target.BooleanLiteral(*boolean) };
    if (auto const common = FindCommonDefault(value, type))
    {
        auto const literal = target.CommonDefaultLiteral(*common);
        return std::string { literal.empty() ? expression : literal };
    }
    return TranslateStringLiteral(target, value);
}

namespace
{
    /// The type of a column whose text no code page limits.
    SqlColumnTypeDefinition WideTextType(SqlColumnTypeDefinition const& type)
    {
        if (auto const* const varchar = std::get_if<Varchar>(&type))
            return NVarchar { .size = varchar->size };
        if (auto const* const character = std::get_if<Char>(&type))
        {
            // The longest NCHAR.
            constexpr auto MaxNCharLength = std::size_t { 4000 };
            if (character->size > MaxNCharLength)
                return NVarchar { .size = character->size };
            return NChar { .size = character->size };
        }
        if (std::holds_alternative<Text>(type))
            return NVarchar { .size = 0 };
        return type;
    }

    /// Gives every schema its name in the target.
    /// @return Nothing, or the tables that would then have the same name.
    std::expected<void, std::string> RenameSchemas(std::map<std::string, TableInfo>& tableMap,
                                                   SqlQueryFormatter const& target)
    {
        auto names = std::set<TableKey> {};
        for (auto& [key, info]: tableMap)
        {
            info.schema = target.RestoredSchemaName(info.schema);
            for (auto& foreignKey: info.foreignKeys)
            {
                auto& foreignSchema = foreignKey.foreignKey.table.schema;
                foreignSchema = std::string { target.RestoredSchemaName(foreignSchema) };
                auto& referencedSchema = foreignKey.primaryKey.table.schema;
                referencedSchema = std::string { target.RestoredSchemaName(referencedSchema) };
            }
            if (!names.emplace(info.schema, info.name.empty() ? key : info.name).second)
                return std::unexpected { std::format(
                    "the target database cannot have the schema of {}, and its table of that name in the schema {} comes "
                    "from the archive, too",
                    QuotedName(key),
                    QuotedName(info.schema)) };
        }
        return {};
    }

    /// Changes the type and the default of @p column to what the target has for them.
    /// @param column The column of the archive, changed in place.
    /// @param source The formatter of the database the archive comes from; null if that is not known.
    /// @param target The formatter of the database that is restored into.
    void AdaptColumn(SqlColumnDeclaration& column, SqlQueryFormatter const* source, SqlQueryFormatter const& target)
    {
        // An older archive holds the default of a PostgreSQL SERIAL column.
        if (source != nullptr && source->DefaultDrawsFromSequence(column.defaultValue))
        {
            column.defaultValue.clear();
            if (column.primaryKey != SqlPrimaryKeyType::NONE)
                column.primaryKey = SqlPrimaryKeyType::AUTO_INCREMENT;
            else if (!column.identity)
                column.identity = SqlIdentityDefinition {};
        }
        if (source != nullptr && !source->DistinguishesNarrowAndWideText() && target.DistinguishesNarrowAndWideText())
            column.type = WideTextType(column.type);
        if (source == &target)
            return;
        if (auto* const binary = std::get_if<VarBinary>(&column.type))
            binary->rowVersion = false;
        if (!column.defaultValue.empty())
            column.defaultValue = TranslateColumnDefault(target, column.type, column.defaultValue);
    }

    /// Takes the foreign keys to tables of other schemas off a table, for a target without schemas.
    ///
    /// Such a key refers to a table that is not in the archive, and could only find another one in the target.
    /// @param info The table, changed in place.
    /// @param key The name of the table in the archive.
    /// @param progress Receives a warning for each key.
    void LeaveOutKeysToOtherSchemas(TableInfo& info, std::string const& key, ProgressManager& progress)
    {
        std::erase_if(info.foreignKeys, [&](SqlSchema::ForeignKeyConstraint const& foreignKey) {
            auto const& referenced = foreignKey.primaryKey.table;
            auto const isForeign = !referenced.schema.empty() && referenced.schema != info.schema;
            if (isForeign)
                Warn(progress,
                     key,
                     std::format("The foreign key to {}.{} is left out, as the target database has no schemas",
                                 QuotedName(referenced.schema),
                                 QuotedName(referenced.table)));
            return isForeign;
        });
    }
} // namespace

std::expected<void, std::string> AdaptTablesToTarget(std::map<std::string, TableInfo>& tableMap,
                                                     SqlServerType sourceServerType,
                                                     SqlQueryFormatter const& target,
                                                     ProgressManager& progress)
{
    if (auto renamed = RenameSchemas(tableMap, target); !renamed)
        return renamed;

    auto const* const source = SqlQueryFormatter::Get(sourceServerType);
    for (auto& [key, info]: tableMap)
    {
        for (auto& column: info.columns)
            AdaptColumn(column, source, target);
        if (!target.SupportsSchemas())
            LeaveOutKeysToOtherSchemas(info, key, progress);
    }
    return {};
}

bool SurvivesAsDouble(std::string_view text)
{
    constexpr auto SafeDigits = 15;
    auto const isDigit = [](char c) {
        return c >= '0' && c <= '9';
    };
    auto const magnitude = text.starts_with('-') || text.starts_with('+') ? text.substr(1) : text;
    auto const point = magnitude.find('.');
    auto const fraction = point == std::string_view::npos ? std::string_view {} : magnitude.substr(point + 1);
    if (!std::ranges::all_of(magnitude.substr(0, point), isDigit) || !std::ranges::all_of(fraction, isDigit))
        return true;
    if (std::ranges::count_if(magnitude, isDigit) <= SafeDigits)
        return true;
    auto const value = Lightweight::detail::ParseFloat<double>(magnitude.data(), magnitude.data() + magnitude.size());
    return value && std::format("{:.{}f}", *value, fraction.size()) == magnitude;
}

} // namespace Lightweight::SqlBackup::detail
