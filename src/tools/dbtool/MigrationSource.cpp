// SPDX-License-Identifier: Apache-2.0

#include "MigrationSource.hpp"

#include <Lightweight/Utils.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <stdexcept>
#include <variant>
#include <vector>

namespace Lightweight::Tools
{

namespace
{
    using namespace std::string_view_literals;

    /// The columns of the migration's code after which a comment is wrapped.
    constexpr auto CommentWidth = std::size_t { 110 };

    std::string Quoted(std::string_view text)
    {
        return std::format("\"{}\"", EscapeForStringLiteral(text));
    }

    std::string QuotedList(std::vector<std::string> const& names)
    {
        auto text = std::string {};
        for (auto const& name: names)
            text += std::format("{}{}", text.empty() ? "" : ", ", Quoted(name));
        return std::format("{{ {} }}", text);
    }

    /// Joins the designated initializers of an aggregate, leaving out the empty ones.
    std::string Aggregate(std::string_view type, std::vector<std::string> const& members)
    {
        auto text = std::string {};
        for (auto const& member: members)
            if (!member.empty())
                text += std::format("{}{}", text.empty() ? "" : ", ", member);
        auto const prefix = type.empty() ? std::string {} : std::format("{} ", type);
        return text.empty() ? std::format("{}{{}}", prefix) : std::format("{}{{ {} }}", prefix, text);
    }

    std::string Flag(std::string_view name, bool value)
    {
        return value ? std::format(".{} = true", name) : std::string {};
    }

    std::string TypeCode(SqlColumnTypeDefinition const& type)
    {
        using namespace SqlColumnTypeDefinitions;
        auto const sized = [](std::string_view name, auto const& value) {
            return std::format("{} {{ {} }}", name, value.size);
        };
        auto const sizedText = [](std::string_view name, auto const& value) {
            return Aggregate(name, { std::format(".size = {}", value.size), Flag("legacyLob", value.legacyLob) });
        };
        return std::visit(
            detail::overloaded {
                [](Bigint const&) { return std::string { "Bigint {}" }; },
                [&](Binary const& value) { return sized("Binary", value); },
                [](Bool const&) { return std::string { "Bool {}" }; },
                [&](Char const& value) { return sized("Char", value); },
                [](Date const&) { return std::string { "Date {}" }; },
                [](DateTime const&) { return std::string { "DateTime {}" }; },
                [](Decimal const& value) {
                    return std::format("Decimal {{ .precision = {}, .scale = {} }}", value.precision, value.scale);
                },
                [](Guid const&) { return std::string { "Guid {}" }; },
                [](Integer const&) { return std::string { "Integer {}" }; },
                [&](NChar const& value) { return sized("NChar", value); },
                [&](NVarchar const& value) { return sizedText("NVarchar", value); },
                [](Real const& value) { return std::format("Real {{ .precision = {} }}", value.precision); },
                [](Tinyint const&) { return std::string { "Tinyint {}" }; },
                [](Smallint const&) { return std::string { "Smallint {}" }; },
                [&](Text const& value) { return value.size == 0 ? std::string { "Text {}" } : sized("Text", value); },
                [](Time const&) { return std::string { "Time {}" }; },
                [](Timestamp const& value) {
                    return Aggregate(
                        "Timestamp",
                        { value.fractionDigits ? std::format(".fractionDigits = {}", *value.fractionDigits) : std::string {},
                          Flag("withTimeZone", value.withTimeZone) });
                },
                [](VarBinary const& value) {
                    return Aggregate("VarBinary",
                                     { std::format(".size = {}", value.size),
                                       Flag("legacyLob", value.legacyLob),
                                       Flag("rowVersion", value.rowVersion) });
                },
                [&](Varchar const& value) { return sizedText("Varchar", value); },
            },
            type);
    }

    std::string NullableCode(SqlNullable nullable)
    {
        return std::format("Lightweight::SqlNullable::{}", nullable == SqlNullable::Null ? "Null" : "NotNull");
    }

    std::string ActionCode(std::string_view member, SqlForeignKeyAction action)
    {
        /// Indexed by `SqlForeignKeyAction`.
        static constexpr auto Names = std::array { "NoAction"sv, "Restrict"sv, "Cascade"sv, "SetNull"sv, "SetDefault"sv };
        return action == SqlForeignKeyAction::NoAction ? std::string {}
                                                       : std::format(".{} = Lightweight::SqlForeignKeyAction::{}",
                                                                     member,
                                                                     Names.at(static_cast<std::size_t>(action)));
    }

    std::string ReferenceCode(SqlForeignKeyReferenceDefinition const& reference)
    {
        return Aggregate({},
                         { std::format(".tableName = {}", Quoted(reference.tableName)),
                           std::format(".columnName = {}", Quoted(reference.columnName)),
                           ActionCode("onDelete", reference.onDelete),
                           ActionCode("onUpdate", reference.onUpdate),
                           reference.schemaName.empty() ? std::string {}
                                                        : std::format(".schemaName = {}", Quoted(reference.schemaName)) });
    }

    std::string PrimaryKeyCode(SqlPrimaryKeyType type)
    {
        /// Indexed by `SqlPrimaryKeyType`.
        static constexpr auto Names = std::array { "NONE"sv, "MANUAL"sv, "AUTO_INCREMENT"sv, "GUID"sv };
        return type == SqlPrimaryKeyType::NONE ? std::string {}
                                               : std::format(".primaryKey = Lightweight::SqlPrimaryKeyType::{}",
                                                             Names.at(static_cast<std::size_t>(type)));
    }

    std::string IdentityCode(SqlIdentityDefinition const& identity)
    {
        return Aggregate("Lightweight::SqlIdentityDefinition",
                         { std::format(".start = {}", identity.start),
                           std::format(".increment = {}", identity.increment),
                           Flag("generatedAlways", identity.generatedAlways) });
    }

    /// Every member of the column, for one that no method of the builder describes.
    std::string DeclarationCode(SqlColumnDeclaration const& column)
    {
        return std::format(
            ".Column({})",
            Aggregate(
                "Lightweight::SqlColumnDeclaration",
                { std::format(".name = {}", Quoted(column.name)),
                  std::format(".type = {}", TypeCode(column.type)),
                  PrimaryKeyCode(column.primaryKey),
                  column.foreignKey ? std::format(".foreignKey = Lightweight::SqlForeignKeyReferenceDefinition {}",
                                                  ReferenceCode(*column.foreignKey))
                                    : std::string {},
                  Flag("required", column.required),
                  Flag("unique", column.unique),
                  column.defaultValue.empty() ? std::string {}
                                              : std::format(".defaultValue = {}", Quoted(column.defaultValue)),
                  Flag("index", column.index),
                  column.primaryKeyIndex == 0 ? std::string {}
                                              : std::format(".primaryKeyIndex = {}", column.primaryKeyIndex),
                  column.identity ? std::format(".identity = {}", IdentityCode(*column.identity)) : std::string {},
                  column.collation.empty() ? std::string {} : std::format(".collation = {}", Quoted(column.collation)) }));
    }

    std::string ColumnCode(SqlColumnDeclaration const& column, bool isWholeKey)
    {
        auto const isKey = column.primaryKey != SqlPrimaryKeyType::NONE;
        auto const isPlain = column.defaultValue.empty() && column.collation.empty()
                             && (!column.identity || (isKey && *column.identity == SqlIdentityDefinition {}));
        auto const nameAndType = std::format("{}, {}", Quoted(column.name), TypeCode(column.type));
        if (!isPlain || (isKey && (!isWholeKey || column.foreignKey || column.primaryKey == SqlPrimaryKeyType::GUID)))
            return DeclarationCode(column);
        if (isKey)
            return std::format(".{}({})",
                               column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT ? "PrimaryKeyWithAutoIncrement"
                                                                                      : "PrimaryKey",
                               nameAndType);

        auto const* const suffix = [&] {
            if (column.index)
                return column.unique ? ".UniqueIndex()" : ".Index()";
            return column.unique ? ".Unique()" : "";
        }();
        if (column.foreignKey)
            return std::format(".{}({}, {}){}",
                               column.required ? "RequiredForeignKey" : "ForeignKey",
                               nameAndType,
                               ReferenceCode(*column.foreignKey),
                               suffix);
        return std::format(".{}({}){}", column.required ? "RequiredColumn" : "Column", nameAndType, suffix);
    }

    [[noreturn]] void RefuseStep()
    {
        throw std::invalid_argument("dbtool cannot write this migration step as source code");
    }

    std::string CommandCode(SqlAlterTableCommand const& command)
    {
        using namespace SqlAlterTableCommands;
        return std::visit(
            detail::overloaded {
                [](AddColumn const& add) {
                    return std::format(".{}({}, {})",
                                       add.nullable == SqlNullable::Null ? "AddNotRequiredColumn" : "AddColumn",
                                       Quoted(add.columnName),
                                       TypeCode(add.columnType));
                },
                [](AlterColumn const& alter) {
                    return std::format(".AlterColumn({}, {}, {})",
                                       Quoted(alter.columnName),
                                       TypeCode(alter.columnType),
                                       NullableCode(alter.nullable));
                },
                [](DropColumn const& drop) { return std::format(".DropColumn({})", Quoted(drop.columnName)); },
                [](DropIndex const& drop) { return std::format(".DropIndex({})", Quoted(drop.columnName)); },
                [](AddForeignKey const& add) {
                    return std::format(
                        ".AddForeignKey({}, {})", Quoted(add.columnName), ReferenceCode(add.referencedColumn));
                },
                [](AddCompositeForeignKey const& add) {
                    return std::format(".AddCompositeForeignKey({}, {}, {})",
                                       QuotedList(add.columns),
                                       Quoted(add.referencedTableName),
                                       QuotedList(add.referencedColumns));
                },
                [](DropForeignKey const& drop) { return std::format(".DropForeignKey({})", Quoted(drop.columnName)); },
                [](auto const&) -> std::string { RefuseStep(); },
            },
            command);
    }

    /// One statement on `plan`, its calls below each other.
    std::string Statement(std::string_view call, std::vector<std::string> const& chained)
    {
        auto text = std::format("    plan.{}", call);
        for (auto const& chainedCall: chained)
            text += std::format("\n        {}", chainedCall);
        return text + ";\n";
    }

    std::string CreateTableCode(SqlCreateTablePlan const& step)
    {
        auto const isWholeKey = std::ranges::count_if(step.columns,
                                                      [](SqlColumnDeclaration const& column) {
                                                          return column.primaryKey != SqlPrimaryKeyType::NONE;
                                                      })
                                == 1;
        auto calls = std::vector<std::string> {};
        for (auto const& column: step.columns)
            calls.push_back(ColumnCode(column, isWholeKey));
        return Statement(std::format("CreateTable({})", Quoted(step.tableName)), calls);
    }

    std::string AlterTableCode(SqlAlterTablePlan const& step)
    {
        // An index is dropped by its name through the plan itself.
        auto statements = std::string {};
        auto calls = std::vector<std::string> {};
        for (auto const& command: step.commands)
        {
            auto const* const drop = std::get_if<SqlAlterTableCommands::DropIndex>(&command);
            if (drop && !drop->indexName.empty())
                statements +=
                    Statement(std::format("DropIndex({}, {})", Quoted(drop->indexName), Quoted(step.tableName)), {});
            else
                calls.push_back(CommandCode(command));
        }
        if (!calls.empty())
            statements += Statement(std::format("AlterTable({})", Quoted(step.tableName)), calls);
        return statements;
    }

    std::string StepCode(SqlMigrationPlanElement const& element)
    {
        return std::visit(detail::overloaded {
                              [](SqlCreateTablePlan const& step) { return CreateTableCode(step); },
                              [](SqlAlterTablePlan const& step) { return AlterTableCode(step); },
                              [](SqlDropTablePlan const& step) {
                                  return Statement(std::format("DropTable({})", Quoted(step.tableName)), {});
                              },
                              [](SqlCreateIndexPlan const& step) {
                                  return Statement(std::format("{}({}, {}, {})",
                                                               step.unique ? "CreateUniqueIndex" : "CreateIndex",
                                                               Quoted(step.indexName),
                                                               Quoted(step.tableName),
                                                               QuotedList(step.columns)),
                                                   {});
                              },
                              [](auto const&) -> std::string { RefuseStep(); },
                          },
                          element);
    }

    std::string SchemaOf(SqlMigrationPlanElement const& element)
    {
        return std::visit(detail::overloaded {
                              [](SqlRawSqlPlan const&) { return std::string {}; },
                              [](auto const& step) { return step.schemaName; },
                          },
                          element);
    }

    /// Writes a sentence as a wrapped item of a comment. The full stop keeps a backslash from ending the line, which would
    /// continue the comment.
    std::string CommentItem(std::string_view sentence)
    {
        auto text = std::string {};
        auto line = std::string { "    // -" };
        auto const addWord = [&](std::string_view word) {
            if (line.size() + 1 + word.size() > CommentWidth)
            {
                // A word that ends in a backslash must not end the line either.
                text += line.ends_with('\\') ? line + " .\n" : line + "\n";
                line = "    //  ";
            }
            line += std::format(" {}", word);
        };
        auto words = std::string { sentence } + ".";
        std::ranges::replace_if(words, [](char c) { return static_cast<unsigned char>(c) < 0x20; }, ' ');
        auto rest = std::string_view { words };
        while (!rest.empty())
        {
            auto const end = (std::min) (rest.find(' '), rest.size());
            if (end > 0)
                addWord(rest.substr(0, end));
            rest.remove_prefix((std::min) (end + 1, rest.size()));
        }
        return text + line + "\n";
    }
} // namespace

std::string EscapeForStringLiteral(std::string_view text)
{
    auto escaped = std::string {};
    escaped.reserve(text.size());
    for (char const c: text)
    {
        if (c == '"' || c == '\\')
            escaped += std::format("\\{}", c);
        else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
            escaped += std::format("\\{:03o}", static_cast<unsigned>(static_cast<unsigned char>(c)));
        else
            escaped.push_back(c);
    }
    return escaped;
}

std::string RenderMigrationBody(SqlMigration::MigrationManager::DatabaseChanges const& changes)
{
    auto text = std::string {
        "    // Generated by `dbtool generate` from the differences between the applied migrations and a database.\n"
    };
    if (!changes.byHand.empty())
    {
        text += "    // Check these, and write by hand what the steps below leave out:\n";
        for (auto const& sentence: changes.byHand)
            text += CommentItem(sentence);
    }
    if (changes.steps.empty())
        return text + "    static_cast<void>(plan);\n";

    auto currentSchema = std::string {};
    for (auto const& step: changes.steps)
    {
        text += "\n";
        if (auto schema = SchemaOf(step); schema != currentSchema)
        {
            text += std::format("    plan.WithSchema({});\n", Quoted(schema));
            currentSchema = std::move(schema);
        }
        text += StepCode(step);
    }
    return text;
}

} // namespace Lightweight::Tools
