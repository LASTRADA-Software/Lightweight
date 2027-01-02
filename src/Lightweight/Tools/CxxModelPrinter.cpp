// SPDX-License-Identifier: Apache-2.0

#include "../AsciiCase.hpp"
#include "CxxModelPrinter.hpp"

#include <Lightweight/DataBinder/SqlNumeric.hpp>
#include <Lightweight/SqlQueryFormatter.hpp>

#include <algorithm>
#include <array>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <variant>

using namespace std::string_view_literals;

namespace Lightweight::Tools
{

namespace
{
    /// Writes a generated file as a whole.
    /// @return Nothing, or why the file is not there as it should be, such as for a full disk.
    std::expected<void, std::string> WriteFile(std::filesystem::path const& path, std::string_view content)
    {
        auto file = std::ofstream(path);
        if (!file)
            return std::unexpected(std::format("Failed to create file {}.", path.string()));
        file << content;
        file.close();
        if (!file)
            return std::unexpected(std::format("Failed to write file {}.", path.string()));
        return {};
    }
} // namespace

CxxModelPrinter::CxxModelPrinter(Config config) noexcept:
    _config(std::move(std::move(config)))
{
}

auto CxxModelPrinter::StripSuffix(std::string name) -> std::string
{
    std::string const lowerName = detail::ToAsciiLower(name);
    for (auto const& suffix: _config.stripSuffixes)
    {
        if (lowerName.ends_with(suffix))
            return name.substr(0, name.length() - suffix.length());
    }
    return name;
}

auto CxxModelPrinter::SanitizeName(std::string name) -> std::string
{
    static constexpr auto cxxKeywords =
        std::array { "alignas"sv,
                     "alignof"sv,
                     "asm"sv,
                     "auto"sv,
                     "bool"sv,
                     "break"sv,
                     "case"sv,
                     "catch"sv,
                     "char"sv,
                     "char16_t"sv,
                     "char32_t"sv,
                     "char8_t"sv,
                     "class"sv,
                     "co_await"sv,
                     "co_return"sv,
                     "co_yield"sv,
                     "concept"sv,
                     "const"sv,
                     "const_cast"sv,
                     "consteval"sv,
                     "constexpr"sv,
                     "constinit"sv,
                     "continue"sv,
                     "decltype"sv,
                     "default"sv,
                     "delete"sv,
                     "do"sv,
                     "double"sv,
                     "dynamic_cast"sv,
                     "else"sv,
                     "enum"sv,
                     "explicit"sv,
                     "export"sv, // For modules
                     "extern"sv,
                     "false"sv,
                     "float"sv,
                     "for"sv,
                     "friend"sv,
                     "goto"sv,
                     "if"sv,
                     "import"sv, // For modules
                     "inline"sv,
                     "int"sv,
                     "long"sv,
                     "module"sv, // For modules
                     "mutable"sv,
                     "namespace"sv,
                     "new"sv,
                     "noexcept"sv,
                     "nullptr"sv,
                     "operator"sv,
                     "private"sv,
                     "protected"sv,
                     "public"sv,
                     "register"sv, // Deprecated in C++11, reserved in C++17, removed in C++23 but still reserved.
                     "reinterpret_cast"sv,
                     "requires"sv,
                     "return"sv,
                     "short"sv,
                     "signed"sv,
                     "sizeof"sv,
                     "static"sv,
                     "static_assert"sv,
                     "static_cast"sv,
                     "struct"sv,
                     "switch"sv,
                     "template"sv,
                     "this"sv,
                     "thread_local"sv,
                     "throw"sv,
                     "true"sv,
                     "try"sv,
                     "typedef"sv,
                     "typeid"sv,
                     "typename"sv,
                     "union"sv,
                     "unsigned"sv,
                     "using"sv,
                     "virtual"sv,
                     "void"sv,
                     "volatile"sv,
                     "wchar_t"sv,
                     "while"sv };

    auto const isIdentifierCharacter = [](char c) {
        return c == '_' || ('0' <= c && c <= '9') || ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z')
               || static_cast<unsigned char>(c) >= 0x80;
    };
    std::ranges::replace_if(name, std::not_fn(isIdentifierCharacter), '_');
    if (name.empty() || ('0' <= name.front() && name.front() <= '9'))
        name.insert(name.begin(), '_');

    if (std::ranges::contains(cxxKeywords, name))
        name += "_";

    return name;
}

std::string CxxModelPrinter::StringLiteral(std::string_view text)
{
    auto literal = std::string { '"' };
    for (auto const c: text)
    {
        if (c == '"' || c == '\\')
            literal += '\\';
        if (static_cast<unsigned char>(c) < 0x20)
            literal += std::format("\\{:03o}", static_cast<unsigned>(static_cast<unsigned char>(c)));
        else
            literal += c;
    }
    literal += '"';
    return literal;
}

// "user_id" into "UserId"
// "task_list_entry" into "TaskListEntry"
// "person" into "Person"
// and so on
std::string CxxModelPrinter::FormatTableName(std::string_view name)
{
    std::string result;
    result.reserve(name.size());

    bool makeUpper = true;

    for (auto const& c: name)
    {
        if (c == '_')
        {
            makeUpper = true;
            continue;
        }
        if (makeUpper)
        {
            result += detail::ToAsciiUpper(c);
            makeUpper = false;
        }
        else
        {
            result += detail::ToAsciiLower(c);
        }
    }

    return result;
}

std::string CxxModelPrinter::AliasTableName(std::string_view name) const
{
    return SanitizeName(_config.makeAliases ? FormatTableName(name) : std::string { name });
}

[[nodiscard]] std::expected<void, std::string> CxxModelPrinter::PrintCumulativeHeaderFile(
    std::filesystem::path const& outputDirectory, std::filesystem::path const& cumulativeHeaderFile)
{
    auto content = std::string { "// File is automatically generated using ddl2cpp.\n"
                                 "#pragma once\n"
                                 "\n" };

    auto includes = std::vector<std::string> {};
    includes.reserve(_definitions.size());
    for (auto const& [tableName, definition]: _definitions)
        includes.emplace_back(std::format("{}.hpp", AliasTableName(tableName)));

    std::ranges::sort(includes);

    for (auto const& include: includes)
        content += std::format("#include \"{}\"\n", include);

    return WriteFile(outputDirectory / cumulativeHeaderFile, content);
}

std::expected<void, std::string> CxxModelPrinter::PrintToFiles(std::string_view modelNamespace,
                                                               std::string_view outputDirectory)
{
    auto const directory = std::filesystem::path { outputDirectory };
    auto problems = std::string {};
    auto const write = [&](std::string const& fileName, std::string_view content) {
        auto const written = WriteFile(directory / fileName, content);
        if (!written)
            problems += std::format("{}{}", problems.empty() ? "" : "\n", written.error());
        return written.has_value();
    };

    std::vector<std::string> instantiationSources;
    for (auto const& [tableName, definition]: _definitions)
    {
        auto const headerBase = AliasTableName(tableName);
        auto const headerName = std::format("{}.hpp", headerBase);
        if (!write(headerName, HeaderFileForTheTable(modelNamespace, tableName)) || !_config.generateInstantiations)
            continue;

        auto const sourceName = std::format("{}.cpp", headerBase);
        if (write(sourceName,
                  InstantiationSourceFor(modelNamespace, InstantiationHeaders(headerBase, definition), definition)))
            instantiationSources.emplace_back(sourceName);
    }

    if (_config.generateInstantiations && !instantiationSources.empty())
        write("CMakeLists.txt", InstantiationCMakeLists(std::move(instantiationSources)));

    if (!problems.empty())
        return std::unexpected(std::move(problems));
    return {};
}

std::string CxxModelPrinter::InstantiationCMakeLists(std::vector<std::string> instantiationSources) const
{
    std::ranges::sort(instantiationSources);

    auto cmake = std::ostringstream {};
    auto const& target = _config.instantiationTargetName;
    cmake << "# File is automatically generated using ddl2cpp.\n"
             "# Builds the explicit template instantiations for the generated records so that consuming\n"
             "# translation units (which see the matching `extern template`) don't re-instantiate the\n"
             "# DataMapper relation machinery. Link this target and add this directory's parent to your\n"
             "# include path, then include the generated headers as usual.\n\n";
    cmake << std::format("add_library({} STATIC\n", target);
    for (auto const& source: instantiationSources)
        cmake << std::format("    {}\n", source);
    cmake << ")\n";
    cmake << std::format("target_compile_features({} PUBLIC cxx_std_23)\n", target);
    cmake << std::format("target_link_libraries({} PUBLIC Lightweight::Lightweight)\n", target);
    cmake << std::format("target_include_directories({} PUBLIC ${{CMAKE_CURRENT_SOURCE_DIR}})\n", target);
    return std::move(cmake).str();
}

namespace
{
    /// What stands before the name of a record where a type is expected.
    ///
    /// In the global namespace, a function of the C library may have the same name, such as `log` or `time`, which then
    /// hides the record.
    /// @param modelNamespace The namespace of the records; may be empty.
    /// @return The keyword and a space, or nothing in a namespace.
    constexpr std::string_view RecordKeyword(std::string_view modelNamespace) noexcept
    {
        return modelNamespace.empty() ? "struct "sv : ""sv;
    }
} // namespace

std::string CxxModelPrinter::RecordDescriptorFor(std::string_view modelNamespace, TableInfo const& info)
{
    if (info.structName.empty() || info.members.empty())
        return {};

    auto const qualifiedName =
        modelNamespace.empty() ? info.structName : std::format("{}::{}", modelNamespace, info.structName);

    std::string memberPointers;
    std::string fieldNames;
    for (auto const& [memberId, sqlName]: info.members)
    {
        if (!memberPointers.empty())
        {
            memberPointers += ", ";
            fieldNames += ", ";
        }
        memberPointers += std::format("&{}::{}", qualifiedName, memberId);
        fieldNames += StringLiteral(sqlName);
    }

    return std::format("template <>\n"
                       "struct Lightweight::Description<{4}{0}>\n"
                       "{{\n"
                       "    static constexpr std::size_t FieldCount = {1};\n"
                       "    using Members = Lightweight::RecordMemberList<{2}>;\n"
                       "    static constexpr std::array<std::string_view, {1}> FieldNames = {{ {3} }};\n"
                       "}};\n",
                       qualifiedName,
                       info.members.size(),
                       memberPointers,
                       fieldNames,
                       RecordKeyword(modelNamespace));
}

std::string CxxModelPrinter::ExternTemplateDeclarationFor(std::string_view modelNamespace, TableInfo const& info)
{
    if (info.structName.empty())
        return {};

    auto const qualifiedName =
        modelNamespace.empty() ? info.structName : std::format("{}::{}", modelNamespace, info.structName);

    // ConfigureRelationAutoLoading is the entry point through which the entire (recursive) relation
    // machinery is reached, so declaring it `extern template` keeps that whole closure out of every
    // consuming translation unit; it is instantiated exactly once in the matching .cpp below.
    return std::format("#if !defined(LIGHTWEIGHT_BUILD_MODULES)\n"
                       "extern template void Lightweight::DataMapper::ConfigureRelationAutoLoading<{1}{0}>({1}{0}&);\n"
                       "#endif\n",
                       qualifiedName,
                       RecordKeyword(modelNamespace));
}

std::vector<std::string> CxxModelPrinter::InstantiationHeaders(std::string_view headerBase, TableInfo const& info) const
{
    auto headers = std::vector<std::string> { std::format("{}.hpp", headerBase) };
    for (auto const& [tableName, definition]: _definitions)
        if (definition.structName != info.structName && info.forwardDeclaredTables.contains(definition.structName))
            headers.emplace_back(std::format("{}.hpp", AliasTableName(tableName)));
    return headers;
}

std::string CxxModelPrinter::InstantiationSourceFor(std::string_view modelNamespace,
                                                    std::vector<std::string> const& headerFileNames,
                                                    TableInfo const& info)
{
    if (info.structName.empty())
        return {};

    auto const qualifiedName =
        modelNamespace.empty() ? info.structName : std::format("{}::{}", modelNamespace, info.structName);

    auto includes = std::string {};
    for (auto const& headerFileName: headerFileNames)
        includes += std::format("#include \"{}\"\n", headerFileName);

    return std::format("// File is automatically generated using ddl2cpp.\n"
                       "{1}"
                       "\n"
                       "#if !defined(LIGHTWEIGHT_BUILD_MODULES)\n"
                       "template void Lightweight::DataMapper::ConfigureRelationAutoLoading<{2}{0}>({2}{0}&);\n"
                       "#endif\n",
                       qualifiedName,
                       includes,
                       RecordKeyword(modelNamespace));
}

namespace
{
    /// Stands before the name of a record in the text of another one, until the namespace of both is known.
    constexpr auto RecordNameMark = '\x01';

    /// @param structName The name of a record.
    /// @return The name with the mark in front.
    std::string MarkedRecordName(std::string_view structName)
    {
        return std::format("{}{}", RecordNameMark, structName);
    }
} // namespace

std::string CxxModelPrinter::WithRecordNames(std::string_view modelNamespace, TableInfo const& info)
{
    auto const isNamedLikeMember = [&](std::string_view structName) {
        return std::ranges::any_of(info.members, [&](auto const& member) { return member.first == structName; });
    };
    auto const text = info.text.str();
    auto result = std::string {};
    result.reserve(text.size());
    auto position = std::size_t { 0 };
    while (true)
    {
        auto const mark = text.find(RecordNameMark, position);
        result += text.substr(position, mark - position);
        if (mark == std::string::npos)
            return result;
        position = mark + 1;
        // A member hides the record it is named like, which only a name from the global namespace on then reaches.
        auto const end = text.find_first_of(":,>", position);
        auto const isType = end == std::string::npos || text[end] != ':';
        if (isType)
            result += RecordKeyword(modelNamespace);
        if (isNamedLikeMember(std::string_view { text }.substr(position, end - position)))
            result += modelNamespace.empty() ? std::string { "::" } : std::format("::{}::", modelNamespace);
    }
}

std::string CxxModelPrinter::HeaderFileForTheTable(std::string_view modelNamespace,
                                                   std::string const& tableName) // NOLINT(readability-identifier-naming)
{
    std::stringstream output;
    output << "// File is automatically generated using ddl2cpp.\n";
    output << "#pragma once\n";
    output << "\n";

    auto const& requiredTables = _definitions[tableName].requiredTables;
    for (auto const& requiredTable: requiredTables)
        output << std::format("#include \"{}.hpp\"\n", requiredTable);
    if (!std::empty(requiredTables))
        output << '\n';

    output << "#if !defined(LIGHTWEIGHT_BUILD_MODULES)\n";
    output << "#include <Lightweight/DataMapper/DataMapper.hpp>\n";
    output << "#endif\n";
    output << "\n";
    // Needed by the Description specialization emitted below (not exported by the module).
    output << "#include <array>\n";
    output << "#include <string_view>\n";
    output << "\n";

    if (!modelNamespace.empty())
        output << std::format("namespace {}\n{{\n", modelNamespace);

    output << "\n";

    // Records named by an inverse or through relation are forward-declared rather than included: the
    // child's header already includes this one, so including it back would be a cycle. Every relation
    // stores its records indirectly, so a declaration suffices here.
    auto const& forwardDeclared = _definitions[tableName].forwardDeclaredTables;
    if (!forwardDeclared.empty())
    {
        for (auto const& declared: forwardDeclared)
            if (declared != _definitions[tableName].structName)
                output << std::format("struct {};\n", declared);
        output << '\n';
    }

    output << WithRecordNames(modelNamespace, _definitions[tableName]);
    if (!modelNamespace.empty())
        output << std::format("}} // end namespace {}\n", modelNamespace);

    // Emit the Description<> specialization at global scope so the DataMapper reads
    // pre-baked metadata instead of evaluating reflection (dramatically faster to compile).
    if (auto descriptor = RecordDescriptorFor(modelNamespace, _definitions[tableName]); !descriptor.empty())
        output << '\n' << descriptor;

    // Keep the heavy relation machinery out of consuming TUs (defined once in the matching .cpp).
    if (_config.generateInstantiations)
        if (auto externDecl = ExternTemplateDeclarationFor(modelNamespace, _definitions[tableName]); !externDecl.empty())
            output << '\n' << externDecl;

    return output.str();
}

namespace
{

    /// The initializer of a generated member that may be left out when a record is created: a primary
    /// key, a nullable column or a relation. It lets a designated initializer omit the member without
    /// tripping -Wmissing-designated-field-initializers. A required member (a NOT NULL column) is
    /// declared without one, since it has no default constructor.
    constexpr std::string_view OptionalMemberInitializer = " {}";

    /// @return The initializer to declare the member of @p column with.
    constexpr std::string_view MemberInitializerFor(SqlSchema::Column const& column) noexcept
    {
        return column.isNullable || column.isPrimaryKey ? OptionalMemberInitializer : std::string_view {};
    }

    /// Drops @p initializer for a member named after its own struct, as a self-referencing relation is.
    ///
    /// `Light::HasMany<Employee> Employee {};` inside `struct Employee` is a valid member declaration,
    /// but MSVC parses `Employee {}` as a constructor and rejects it (C2461).
    ///
    /// @param memberName The name the member is declared with.
    /// @param structName The name of the struct declaring it.
    /// @param initializer The initializer the member would otherwise get.
    /// @return @p initializer, or nothing if the member is named like its struct.
    constexpr std::string_view InitializerUnlessNamedLikeStruct(std::string_view memberName,
                                                                std::string_view structName,
                                                                std::string_view initializer) noexcept
    {
        return memberName == structName ? std::string_view {} : initializer;
    }

    /// @return `true` if @p constraint links exactly one column to exactly one column.
    bool IsSingleColumn(SqlSchema::ForeignKeyConstraint const& constraint) noexcept
    {
        return constraint.foreignKey.columns.size() == 1 && constraint.primaryKey.columns.size() == 1;
    }

    /// Whether @p columnName is covered by a single-column unique index or UNIQUE constraint on @p table,
    /// which is what makes a foreign key through it one-to-one rather than one-to-many.
    ///
    /// @param table Table owning the column.
    /// @param columnName Column to test.
    /// @return `true` if a value in that column identifies at most one row.
    bool IsUniquelyIndexed(SqlSchema::Table const& table, std::string_view columnName)
    {
        auto const column = std::ranges::find_if(table.columns, [&](auto const& c) { return c.name == columnName; });
        if (column != table.columns.end() && column->isUnique)
            return true;

        // A single-column primary key is unique too, as is any single-column unique index.
        if (table.primaryKeys.size() == 1 && table.primaryKeys.front() == columnName)
            return true;

        return std::ranges::any_of(table.indexes, [&](SqlSchema::IndexDefinition const& index) {
            return index.isUnique && index.columns.size() == 1 && index.columns.front() == columnName;
        });
    }

    /// Whether the columns of @p table alone allow the child side of @p constraint to be a `BelongsTo` member
    /// rather than a plain `Field`. @ref CxxModelPrinter::ForeignKeysWithoutBelongsTo adds what the other tables
    /// decide.
    ///
    /// Every relation this planner can emit (`HasMany`, `HasOne`, `HasOneThrough`, `HasManyThrough`)
    /// resolves its other end through exactly that `BelongsTo`, so planning one for a foreign key that
    /// does not become one produces a record that does not compile: `InverseBelongsToResolver`
    /// static_asserts on the missing member as soon as `ConfigureRelationAutoLoading` reaches the
    /// relation - which, since the generated `Description<>` lists relation members, it now does (#556).
    ///
    /// @param table The table declaring @p constraint.
    /// @param constraint The candidate foreign key.
    /// @return `true` when the foreign key column becomes a `BelongsTo` member.
    bool AllowsBelongsTo(SqlSchema::Table const& table, SqlSchema::ForeignKeyConstraint const& constraint)
    {
        // Composite: emitted as plain fields (with a warning), so there is no BelongsTo either.
        if (!IsSingleColumn(constraint))
            return false;

        // A column that is both a primary key and a foreign key stays a plain Field - `BelongsTo` cannot
        // be a primary key today (`BelongsTo::IsPrimaryKey` is hard-coded `false`).
        auto const& childColumn = constraint.foreignKey.columns.front();
        if (std::ranges::contains(table.primaryKeys, childColumn))
            return false;

        if (constraint.primaryKey.table != constraint.foreignKey.table)
            return true;

        // A self-reference names a member of the very struct being defined, so it is declarable only
        // when it points at a primary key column emitted *before* it. Otherwise the column falls back
        // to a plain field as well.
        auto const referenced =
            std::ranges::find(table.columns, constraint.primaryKey.columns.front(), &SqlSchema::Column::name);
        if (referenced == table.columns.end() || !referenced->isPrimaryKey)
            return false;

        auto const child = std::ranges::find(table.columns, childColumn, &SqlSchema::Column::name);
        return child != table.columns.end() && referenced < child;
    }

    /// Which foreign keys of a schema become `BelongsTo` members, for planning the relations that need one.
    using EmittedAsBelongsToFn = std::function<bool(SqlSchema::Table const&, SqlSchema::ForeignKeyConstraint const&)>;

    /// Whether @p table is a pure join table: exactly two single-column foreign keys pointing at two
    /// distinct tables, and no columns of its own beyond those keys.
    ///
    /// A join table carrying extra payload columns is deliberately *not* treated as one. Such a table is
    /// an entity in its own right - the association-object shape - and collapsing it into a
    /// `HasManyThrough` would hide the payload, so it keeps its plain record plus `BelongsTo` members.
    ///
    /// @param table Candidate join table.
    /// @param isEmittedAsBelongsTo Whether a foreign key becomes a `BelongsTo` member.
    /// @return The two single-column foreign keys if it qualifies, `std::nullopt` otherwise.
    std::optional<std::pair<SqlSchema::ForeignKeyConstraint, SqlSchema::ForeignKeyConstraint>> AsJoinTable(
        SqlSchema::Table const& table, EmittedAsBelongsToFn const& isEmittedAsBelongsTo)
    {
        auto singleColumnKeys = std::vector<SqlSchema::ForeignKeyConstraint> {};
        for (auto const& constraint: table.foreignKeys)
            if (IsSingleColumn(constraint))
                singleColumnKeys.emplace_back(constraint);

        if (singleColumnKeys.size() != 2 || table.foreignKeys.size() != 2)
            return std::nullopt;

        if (singleColumnKeys[0].primaryKey.table.table == singleColumnKeys[1].primaryKey.table.table)
            return std::nullopt; // both keys point at the same table: not a two-sided join

        // Every column must participate in one of the two foreign keys, or be part of the table's own
        // key. Anything else is payload, which makes this an association object rather than a join table.
        auto const isKeyColumn = [&](std::string const& name) {
            return std::ranges::contains(singleColumnKeys[0].foreignKey.columns, name)
                   || std::ranges::contains(singleColumnKeys[1].foreignKey.columns, name)
                   || std::ranges::contains(table.primaryKeys, name);
        };
        if (!std::ranges::all_of(table.columns, [&](auto const& c) { return isKeyColumn(c.name); }))
            return std::nullopt;

        // A through-relation resolves its join record's owner and far sides through exactly the two
        // BelongsTo members, so a join table whose foreign keys do not become BelongsTo cannot satisfy
        // the relation it would otherwise imply - the generated code would not compile. The classic
        // composite-key join table (its primary key *is* its two foreign keys) is the common case here.
        // Skip it for the same reason EmitInverseRelation does: no BelongsTo, no relation (#556).
        if (!isEmittedAsBelongsTo(table, singleColumnKeys[0]) || !isEmittedAsBelongsTo(table, singleColumnKeys[1]))
            return std::nullopt;

        return std::pair { singleColumnKeys[0], singleColumnKeys[1] };
    }

    /// Emits the `HasOneThrough`/`HasManyThrough` relation for one side of a resolved join table.
    ///
    /// @param table The join table itself.
    /// @param ownerKey The foreign key naming the owner this relation is planned for.
    /// @param farKey The join table's other foreign key, naming the record @p ownerKey's owner reaches.
    /// @param isAmbiguous Whether more than one foreign key runs between two given tables.
    /// @param plan The plan to add the relation to, keyed by owner table name.
    template <typename IsAmbiguousFn>
    void EmitThroughRelation(SqlSchema::Table const& table,
                             SqlSchema::ForeignKeyConstraint const& ownerKey,
                             SqlSchema::ForeignKeyConstraint const& farKey,
                             IsAmbiguousFn const& isAmbiguous,
                             CxxModelPrinter::RelationPlan& plan)
    {
        auto const& ownerTable = ownerKey.primaryKey.table.table;
        auto const& farTable = farKey.primaryKey.table.table;

        // Scalar when the join record's *owner*-side key is uniquely indexed: at most one join row per
        // owner, so the owner sees a single far record rather than a collection. The far key's own
        // uniqueness governs the *other* direction's cardinality, not this one - a join row always
        // references exactly one far row regardless of uniqueness, so checking farKey here would test
        // something that is trivially always true.
        auto const ownerIsUnique = IsUniquelyIndexed(table, ownerKey.foreignKey.columns.front());

        plan[ownerTable].emplace_back(CxxModelPrinter::PlannedRelation {
            .kind = ownerIsUnique ? CxxModelPrinter::PlannedRelation::Kind::HasOneThrough
                                  : CxxModelPrinter::PlannedRelation::Kind::HasManyThrough,
            .ownerTable = ownerTable,
            .referencedTable = farTable,
            .throughTable = table.name,
            .ownerForeignKeyColumn = ownerKey.foreignKey.columns.front(),
            .referencedForeignKeyColumn = farKey.foreignKey.columns.front(),
            .ownerSelectorRequired = isAmbiguous(table.name, ownerTable),
            .referencedSelectorRequired = isAmbiguous(table.name, farTable),
            // Named after the far table: `project.users` rather than `project.projectUsers`, since the
            // join table is an implementation detail of the relation.
            .memberName = farTable,
        });
    }

    /// Emits the inverse `HasOne`/`HasMany` relation implied by one single-column foreign key, unless it
    /// does not become a `BelongsTo` (see @ref CxxModelPrinter::ForeignKeysWithoutBelongsTo) or points outside the generated
    /// set.
    ///
    /// @param table The table declaring @p constraint.
    /// @param constraint The candidate foreign key.
    /// @param isEmittedAsBelongsTo Whether a foreign key becomes a `BelongsTo` member.
    /// @param byName Resolves a table by name within the generated set.
    /// @param isAmbiguous Whether more than one foreign key runs between two given tables.
    /// @param plan The plan to add the relation to, keyed by owner table name.
    template <typename ByNameFn, typename IsAmbiguousFn>
    void EmitInverseRelation(SqlSchema::Table const& table,
                             SqlSchema::ForeignKeyConstraint const& constraint,
                             EmittedAsBelongsToFn const& isEmittedAsBelongsTo,
                             ByNameFn const& byName,
                             IsAmbiguousFn const& isAmbiguous,
                             CxxModelPrinter::RelationPlan& plan)
    {
        // HasMany/HasOne resolves its inverse through the child's BelongsTo member. Where the column
        // emission site declines to emit one - a composite key, a column that is also a primary key, a
        // self-reference that cannot name its target, a key that closes a circle - the relation cannot be satisfied and the
        // generated record fails to compile (#556).
        if (!isEmittedAsBelongsTo(table, constraint))
            return;

        auto const& ownerTable = constraint.primaryKey.table.table;
        if (byName(ownerTable) == nullptr)
            return; // references a table outside the generated set

        auto const& childColumn = constraint.foreignKey.columns.front();

        // Scalar when the child's own foreign key is uniquely indexed: one child per owner.
        auto const childIsUnique = IsUniquelyIndexed(table, childColumn);

        plan[ownerTable].emplace_back(CxxModelPrinter::PlannedRelation {
            .kind = childIsUnique ? CxxModelPrinter::PlannedRelation::Kind::HasOne
                                  : CxxModelPrinter::PlannedRelation::Kind::HasMany,
            .ownerTable = ownerTable,
            .referencedTable = table.name,
            .throughTable = {},
            .ownerForeignKeyColumn = childColumn,
            .referencedForeignKeyColumn = {},
            .ownerSelectorRequired = isAmbiguous(table.name, ownerTable),
            .referencedSelectorRequired = false,
            // Named after the child table. Where several foreign keys from the same child table land
            // here the names would collide, so distinguish those by the foreign key column - which is
            // exactly the set that also needs a selector.
            .memberName = isAmbiguous(table.name, ownerTable) ? std::format("{}_{}", table.name, childColumn) : table.name,
        });
    }

    /// The records each record needs complete, as far as decided.
    using NeededRecords = std::unordered_map<std::string_view, std::vector<std::string_view>>;

    /// @param needs The needs decided so far.
    /// @param needed A record.
    /// @param table Another record.
    /// @return Whether @p table needs @p needed complete, itself or through others.
    [[nodiscard]] bool IsNeededBy(NeededRecords const& needs, std::string_view needed, std::string_view table)
    {
        auto visited = std::unordered_set<std::string_view> { table };
        auto open = std::vector { table };
        while (!open.empty())
        {
            auto const current = open.back();
            open.pop_back();
            if (current == needed)
                return true;
            auto const next = needs.find(current);
            if (next == needs.end())
                continue;
            std::ranges::copy_if(
                next->second, std::back_inserter(open), [&](auto name) { return visited.insert(name).second; });
        }
        return false;
    }

} // namespace

CxxModelPrinter::ForeignKeyColumns CxxModelPrinter::ForeignKeysWithoutBelongsTo(std::vector<SqlSchema::Table> const& tables)
{
    auto tablesByName = std::unordered_map<std::string_view, SqlSchema::Table const*> {};
    for (auto const& table: tables)
        tablesByName.emplace(table.name, &table);

    auto needs = NeededRecords {};
    auto const keepsBelongsTo = [&](SqlSchema::Table const& table, SqlSchema::ForeignKeyConstraint const& constraint) {
        if (!AllowsBelongsTo(table, constraint))
            return false;
        auto const parent = tablesByName.find(constraint.primaryKey.table.table);
        if (parent == tablesByName.end() || parent->second == &table)
            return true;
        auto const& columns = parent->second->columns;
        auto const referenced = std::ranges::find(columns, constraint.primaryKey.columns.front(), &SqlSchema::Column::name);
        if (referenced != columns.end() && !referenced->isPrimaryKey)
            return false;
        if (IsNeededBy(needs, table.name, parent->first))
            return false;
        needs[table.name].push_back(parent->first);
        return true;
    };

    auto plain = ForeignKeyColumns {};
    for (auto const& table: tables)
    {
        for (auto const& constraint: table.foreignKeys)
        {
            if (IsSingleColumn(constraint) && !keepsBelongsTo(table, constraint))
                plain.emplace(table.name, constraint.foreignKey.columns.front());
        }
    }
    return plain;
}

CxxModelPrinter::RelationPlan CxxModelPrinter::PlanRelations(std::vector<SqlSchema::Table> const& tables)
{
    auto plan = RelationPlan {};

    // Built once up front rather than scanned per lookup: relation planning resolves a table by name
    // for every foreign key of every table, which made the previous linear scan quadratic in schema
    // size (hundreds of tables on the schemas this generator targets).
    auto tablesByName = std::unordered_map<std::string_view, SqlSchema::Table const*> {};
    tablesByName.reserve(tables.size());
    for (auto const& table: tables)
        tablesByName.emplace(table.name, &table);

    auto const byName = [&](std::string_view name) -> SqlSchema::Table const* {
        auto const it = tablesByName.find(name);
        return it != tablesByName.end() ? it->second : nullptr;
    };

    auto const isEmittedAsBelongsTo = [plainKeys = ForeignKeysWithoutBelongsTo(tables)](
                                          SqlSchema::Table const& table, SqlSchema::ForeignKeyConstraint const& constraint) {
        return IsSingleColumn(constraint) && !plainKeys.contains({ table.name, constraint.foreignKey.columns.front() });
    };

    // How many single-column foreign keys run from one table to another. A count above one makes the
    // inverse ambiguous, so the selector naming the foreign key column becomes mandatory.
    auto foreignKeyMultiplicity = std::map<std::pair<std::string, std::string>, size_t> {};
    for (auto const& table: tables)
        for (auto const& constraint: table.foreignKeys)
            if (IsSingleColumn(constraint))
                ++foreignKeyMultiplicity[{ table.name, constraint.primaryKey.table.table }];

    auto const isAmbiguous = [&](std::string const& child, std::string const& owner) {
        auto const it = foreignKeyMultiplicity.find({ child, owner });
        return it != foreignKeyMultiplicity.end() && it->second > 1;
    };

    // Join tables are consumed as through-relations rather than contributing a HasMany of their own,
    // so resolve them first and remember which tables they were.
    auto joinTables = std::set<std::string> {};

    for (auto const& table: tables)
    {
        auto const joinKeys = AsJoinTable(table, isEmittedAsBelongsTo);
        if (!joinKeys.has_value())
            continue;

        joinTables.emplace(table.name);

        // One through-relation on each side, each hopping to the other side's target.
        auto const& [leftKey, rightKey] = *joinKeys;
        EmitThroughRelation(table, leftKey, rightKey, isAmbiguous, plan);
        EmitThroughRelation(table, rightKey, leftKey, isAmbiguous, plan);
    }

    // Every remaining single-column foreign key yields an inverse collection on the referenced side.
    for (auto const& table: tables)
    {
        if (joinTables.contains(table.name))
            continue;

        for (auto const& constraint: table.foreignKeys)
            EmitInverseRelation(table, constraint, isEmittedAsBelongsTo, byName, isAmbiguous, plan);
    }

    return plan;
}

SqlSchema::ForeignKeyConstraint const& CxxModelPrinter::GetForeignKey(
    SqlSchema::Column const& column, std::vector<SqlSchema::ForeignKeyConstraint> const& foreignKeys)
{
    auto it = std::ranges::find_if(foreignKeys, [&](SqlSchema::ForeignKeyConstraint const& foreignKey) {
        return std::ranges::contains(foreignKey.foreignKey.columns, column.name);
    });
    if (it != foreignKeys.end())
        return *it;

    throw std::runtime_error(
        std::format("Foreign key not found for {} in table {}",
                    column.name,
                    column.foreignKeyConstraint->foreignKey.table)); // NOLINT(bugprone-unchecked-optional-access)
}

std::string CxxModelPrinter::MakeDecimalPrecisionNote(SqlSchema::Column const& column)
{
    auto const* const decimal = std::get_if<SqlColumnTypeDefinitions::Decimal>(&column.type);
    if (decimal == nullptr)
        return {};

    // Number of significant decimal digits an IEEE-754 double preserves. `SqlNumeric`'s binder
    // deliberately routes SQLite and MS SQL Server through SQL_C_DOUBLE (see
    // `NativeNumericSupportIsBroken`), so on those backends this is all a value carries — no
    // matter how wide the column was declared.
    constexpr auto fallbackDigits = static_cast<std::size_t>(std::numeric_limits<double>::digits10);

    // Widest precision `SqlNumeric` accepts. This is toolchain-independent — `Int128` supplies a
    // software 128-bit carrier where the compiler has no native one — so it is equally the bound of
    // whichever toolchain built ddl2cpp and of whichever one compiles the generated header.
    constexpr auto maxPrecision = SqlMaxNumericPrecision;

    std::string note;

    if (decimal->precision > fallbackDigits && decimal->precision <= maxPrecision)
        note += std::format("    // NOTE: DECIMAL({}, {}) declares {} digits, but SqlNumeric transfers this column through\n"
                            "    //       SQL_C_DOUBLE on SQLite and MS SQL Server, which carries only {}. The low {}\n"
                            "    //       digit(s) are lost silently there — e.g. MS SQL Server reads its own `money`\n"
                            "    //       maximum 922337203685477.5807 back as 922337203685477.6250. Read the column as\n"
                            "    //       a string if those digits matter. See docs/data-binder.md.\n",
                            decimal->precision,
                            decimal->scale,
                            decimal->precision,
                            fallbackDigits,
                            decimal->precision - fallbackDigits);

    if (decimal->precision == 0 || decimal->precision > maxPrecision)
        note += std::format("    // NOTE: {} may hold more digits than the {} SqlDynamicNumeric can carry.\n"
                            "    //       Reading such a value fails. Read this column as a string instead, or narrow it.\n",
                            decimal->precision == 0 ? std::string { "DECIMAL without a precision" }
                                                    : std::format("DECIMAL({}, {})", decimal->precision, decimal->scale),
                            maxPrecision);

    return note;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
std::string CxxModelPrinter::MakeType(
    SqlSchema::Column const& column,
    std::string const& tableName,
    bool forceUnicodeTextColumn,
    std::unordered_map<std::string /*table*/, std::unordered_set<std::string /*column*/>> const& unicodeTextColumnOverrides,
    size_t sqlFixedStringMaxSize)
{
    auto const optional = [&]<typename T>(T&& type) {
        // SQLite reports a key it was not told to be NOT NULL as nullable; a record is still found by a key it has.
        if (column.isNullable && !column.isPrimaryKey)
            return std::format("std::optional<{}>", type);
        return std::string { std::forward<T>(type) };
    };

    auto const shouldForceUnicodeTextColumn = [=] {
        return forceUnicodeTextColumn
               || (unicodeTextColumnOverrides.contains(tableName)
                   && unicodeTextColumnOverrides.at(tableName).contains(column.name));
    };

    using namespace SqlColumnTypeDefinitions;
    return optional(std::visit(
        detail::overloaded {
            [](Bigint const&) -> std::string { return "int64_t"; },
            [](Binary const& type) -> std::string { return std::format("Light::SqlBinary", type.size); },
            [](Bool const&) -> std::string { return "bool"; },
            [&](Char const& type) -> std::string {
                if (type.size == 1 && !shouldForceUnicodeTextColumn())
                    return "char";
                else if (type.size <= sqlFixedStringMaxSize)
                {
                    // CHAR(n) seems to be always right-side whitespace trimmed,
                    // so we use SqlTrimmedFixedString for it.
                    if (shouldForceUnicodeTextColumn())
                        return std::format("Light::SqlTrimmedWideFixedString<{}>", type.size);
                    else
                        return std::format("Light::SqlTrimmedFixedString<{}>", type.size);
                }
                else if (type.size == detail::SqlMaxNumberOfChars<char>() && !shouldForceUnicodeTextColumn())
                {
                    return "Light::SqlMaxDynamicAnsiString";
                }
                else if (type.size == detail::SqlMaxNumberOfChars<wchar_t>() && shouldForceUnicodeTextColumn())
                {
                    return "Light::SqlMaxDynamicWideString";
                }
                else
                {
                    if (shouldForceUnicodeTextColumn())
                        return std::format("Light::SqlDynamicWideString<{}>", type.size);
                    else
                        return std::format("Light::SqlDynamicAnsiString<{}>", type.size);
                }
            },
            [](Date const&) -> std::string { return "Light::SqlDate"; },
            [](DateTime const&) -> std::string { return "Light::SqlDateTime"; },
            [](Decimal const& type) -> std::string {
                // PostgreSQL has a NUMERIC without a precision, which has any number of digits.
                if (type.precision == 0 || type.precision > SqlMaxNumericPrecision)
                    return "Light::SqlDynamicNumeric";
                return std::format("Light::SqlNumeric<{}, {}>", type.precision, type.scale);
            },
            [](Guid const&) -> std::string { return "Light::SqlGuid"; },
            [](Integer const&) -> std::string { return "int32_t"; },
            [=](NChar const& type) -> std::string {
                // NCHAR(n) seems to be always right-side whitespace trimmed,
                // so we use SqlTrimmedFixedString for it.
                if (type.size <= sqlFixedStringMaxSize)
                    return std::format("Light::SqlTrimmedWideFixedString<{}>", type.size);
                else
                    return std::format("Light::SqlDynamicWideString<{}>", type.size);
            },
            [](NVarchar const& type) -> std::string { return std::format("Light::SqlDynamicUtf16String<{}>", type.size); },
            [](Real const& v) -> std::string {
                if (v.precision <= 24)
                    return "float";
                else
                    return "double";
            },
            [](Smallint const&) -> std::string { return "int16_t"; },
            [=](Text const& type) -> std::string {
                if (shouldForceUnicodeTextColumn())
                {

                    if (type.size == detail::SqlMaxNumberOfChars<wchar_t>())
                        return "Light::SqlMaxDynamicWideString";
                    return std::format("Light::SqlDynamicWideString<{}>", type.size);
                }
                else
                {
                    if (type.size == detail::SqlMaxNumberOfChars<char>())
                        return "Light::SqlMaxDynamicAnsiString";
                    return std::format("Light::SqlDynamicAnsiString<{}>", type.size);
                }
            },
            [](Time const&) -> std::string { return "Light::SqlTime"; },
            [](Timestamp const&) -> std::string { return "Light::SqlDateTime"; },
            [](Tinyint const&) -> std::string { return "uint8_t"; },
            [](VarBinary const& type) -> std::string { return std::format("Light::SqlDynamicBinary<{}>", type.size); },
            [&](Varchar const& type) -> std::string {
                if (type.size > 0 && type.size <= sqlFixedStringMaxSize)
                {
                    if (shouldForceUnicodeTextColumn())
                        return std::format("Light::SqlWideString<{}>", type.size);
                    else
                        return std::format("Light::SqlAnsiString<{}>", type.size);
                }
                else
                {
                    if (shouldForceUnicodeTextColumn())
                    {

                        if (type.size == detail::SqlMaxNumberOfChars<wchar_t>())
                            return "Light::SqlMaxDynamicWideString";
                        return std::format("Light::SqlDynamicWideString<{}>", type.size);
                    }
                    else
                    {
                        if (type.size == detail::SqlMaxNumberOfChars<char>())
                            return "Light::SqlMaxDynamicAnsiString";
                        return std::format("Light::SqlDynamicAnsiString<{}>", type.size);
                    }
                }
            },
        },
        column.type));
}

std::optional<std::string> CxxModelPrinter::MapColumnNameOverride(SqlSchema::FullyQualifiedTableName const& tableName,
                                                                  std::string const& columnName) const
{
    using namespace SqlSchema;
    auto const it = _config.columnNameOverrides.find(ColumnIdentifier {
        .table = tableName,
        .column = columnName,
    });
    if (it != _config.columnNameOverrides.end())
        return it->second;
    return std::nullopt;
}

namespace
{
    using TableKey = std::pair<std::string, std::string>; // schema and name

    /// @param tables The tables.
    /// @param newNames The new names of some of them.
    /// @return The tables under their new names, which their foreign keys use, too.
    std::vector<SqlSchema::Table> Renamed(std::vector<SqlSchema::Table> const& tables,
                                          std::map<TableKey, std::string> const& newNames)
    {
        auto result = tables;
        auto const rename = [&](std::string const& schema, std::string& name) {
            if (auto const renamed = newNames.find({ schema, name }); renamed != newNames.end())
                name = renamed->second;
        };
        for (auto& table: result)
        {
            auto const renameInKey = [&](SqlSchema::ForeignKeyConstraint& key) {
                rename(key.foreignKey.table.schema, key.foreignKey.table.table);
                rename(key.primaryKey.table.schema, key.primaryKey.table.table);
            };
            rename(table.schema, table.name);
            std::ranges::for_each(table.foreignKeys, renameInKey);
            std::ranges::for_each(table.externalForeignKeys, renameInKey);
            for (auto& column: table.columns)
                if (column.foreignKeyConstraint)
                    renameInKey(*column.foreignKeyConstraint);
        }
        return result;
    }
} // namespace

std::vector<SqlSchema::Table> CxxModelPrinter::WithDistinctNames(std::vector<SqlSchema::Table> const& tables)
{
    auto const isInDefaultSchema = [this](std::string_view schema) {
        return schema.empty() || _config.defaultSchema.empty() || schema == _config.defaultSchema;
    };

    // Different tables can have the same record name: those of the same name in two schemas, or `a b` and `a_b`.
    // The table of the default schema, one that is named like the record, or else the first one, keeps its name.
    auto const rank = [&](SqlSchema::Table const& table) {
        auto const isElsewhere = !_config.defaultSchema.empty() && table.schema != _config.defaultSchema;
        return std::pair { isElsewhere, AliasTableName(table.name) != table.name };
    };
    auto keepsName = std::map<std::string, SqlSchema::Table const*> {};
    for (auto const& table: tables)
    {
        auto const [kept, isFirst] = keepsName.emplace(AliasTableName(table.name), &table);
        if (!isFirst && rank(table) < rank(*kept->second))
            kept->second = &table;
    }

    auto newNames = std::map<TableKey, std::string> {};
    auto usedRecordNames = std::set<std::string> {};
    for (auto const& [recordName, table]: keepsName)
        usedRecordNames.insert(recordName);
    for (auto const& table: tables)
    {
        auto name = table.name;
        if (auto const* const kept = keepsName.at(AliasTableName(table.name)); kept != &table)
        {
            auto const base = table.schema == kept->schema ? table.name : std::format("{}_{}", table.schema, table.name);
            name = base;
            auto number = 1;
            while (!usedRecordNames.insert(AliasTableName(name)).second)
                name = std::format("{}_{}", base, ++number);
            _warningOnSharedTableName.push_back(
                std::format("{} -> {}",
                            table.schema.empty() ? table.name : std::format("{}.{}", table.schema, table.name),
                            AliasTableName(name)));
        }
        newNames.emplace(TableKey { table.schema, table.name }, name);
        if (name != table.name || !isInDefaultSchema(table.schema))
            _databaseTables.insert_or_assign(name,
                                             DatabaseTable {
                                                 .name = table.name,
                                                 .reference = SqlQueryFormatter::FormatTableName(table.schema, table.name),
                                             });
    }

    return Renamed(tables, newNames);
}

std::string const& CxxModelPrinter::DatabaseTableName(std::string const& table) const
{
    auto const found = _databaseTables.find(table);
    return found != _databaseTables.end() ? found->second.name : table;
}

void CxxModelPrinter::ResolveOrderAndPrintTable(std::vector<SqlSchema::Table> const& schemaTables)
{
    auto const tables = WithDistinctNames(schemaTables);

    // Inverse and through relations are a property of the whole schema, not of one table, so plan
    // them once here and hand each table its own share below. The same goes for the foreign keys that
    // cannot be a relation at all.
    auto const relationPlan = PlanRelations(tables);
    _plainForeignKeys = ForeignKeysWithoutBelongsTo(tables);

    auto tablesByName = std::unordered_map<std::string_view, SqlSchema::Table const*> {};
    for (auto const& table: tables)
        tablesByName.emplace(table.name, &table);

    // A table comes after the ones its `BelongsTo` members name, whose member names it needs. That always ends,
    // because the foreign key that would close a circle is a plain field.
    auto started = std::unordered_set<SqlSchema::Table const*> {};
    auto open = std::vector<SqlSchema::Table const*> {};
    for (auto const& root: tables)
    {
        open.push_back(&root);
        while (!open.empty())
        {
            auto const& table = *open.back();
            if (started.insert(&table).second)
            {
                for (auto const& foreignKey: table.foreignKeys)
                {
                    auto const parent = tablesByName.find(foreignKey.primaryKey.table.table);
                    if (parent != tablesByName.end() && !started.contains(parent->second) && IsSingleColumn(foreignKey)
                        && !_plainForeignKeys.contains({ table.name, foreignKey.foreignKey.columns.front() }))
                        open.push_back(parent->second);
                }
                continue;
            }
            open.pop_back();
            if (_definitions.contains(table.name))
                continue;
            auto const planned = relationPlan.find(table.name);
            PrintTable(table, planned != relationPlan.end() ? planned->second : std::vector<PlannedRelation> {});
        }
    }
}

std::string CxxModelPrinter::ReferencedMemberName(std::string const& table, std::string const& column) const
{
    // The name may differ from what its column's name yields: by an override, for a keyword, or to be unique.
    if (auto const definition = _definitions.find(table); definition != _definitions.end())
    {
        auto const& members = definition->second.members;
        if (auto const member = std::ranges::find(members, column, &std::pair<std::string, std::string>::second);
            member != members.end())
            return member->first;
    }
    return MapColumnNameOverride({ .catalog = {}, .schema = {}, .table = DatabaseTableName(table) }, column)
        .value_or(SanitizeName(FormatName(column, _config.formatType)));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void CxxModelPrinter::PrintTable(SqlSchema::Table const& table, std::vector<PlannedRelation> const& relationPlan)
{
    auto& definition = _definitions[table.name];
    std::string cxxPrimaryKeys;
    for (auto const& key: table.primaryKeys)
    {
        if (!cxxPrimaryKeys.empty())
            cxxPrimaryKeys += ", ";
        cxxPrimaryKeys += '"' + key + '"';
    }

    // corresponds to the column name in the sql table
    auto const needsRealName = [&](std::string_view name) {
        auto const formatted = FormatName(name, _config.formatType);
        return _config.makeAliases || SanitizeName(formatted) != formatted || SanitizeName(std::string { name }) != name;
    };
    auto aliasName = [&](std::string_view name) {
        if (needsRealName(name))
            return std::format(", Light::SqlRealName {{ {} }}", StringLiteral(name));
        return std::string {};
    };

    auto aliasNameOrNullopt = [&](std::string_view name) {
        if (needsRealName(name))
            return std::format(", Light::SqlRealName {{ {} }}", StringLiteral(name));
        return std::string { ", std::nullopt" };
    };

    // Decided from the same column flag the per-column branch below keys on, so the two cannot drift.
    auto const primaryKeyColumnCount = std::ranges::count_if(table.columns, &SqlSchema::Column::isPrimaryKey);
    auto const primaryKeyPart = [this, primaryKeyColumnCount](SqlSchema::Column const& column) {
        // A composite key is always supplied by the caller: neither client-side auto-assignment nor a
        // server-side identity can produce more than one value, and DataMapper::Create() rejects
        // several generated key members (#609).
        if (primaryKeyColumnCount > 1 && _config.primaryKeyAssignment != PrimaryKey::No)
            return ", Light::PrimaryKey::Manual"sv;
        switch (_config.primaryKeyAssignment)
        {
            case PrimaryKey::ServerSideAutoIncrement: {
                using namespace SqlColumnTypeDefinitions;
                auto const isInteger = std::holds_alternative<Integer>(column.type);
                if (column.isAutoIncrement || (isInteger && _config.integerPrimaryKeyCountsUp))
                    return ", Light::PrimaryKey::ServerSideAutoIncrement"sv;
                // The database gives no value itself; the DataMapper can for these types.
                auto const canBeAssigned = isInteger || std::holds_alternative<Bigint>(column.type)
                                           || std::holds_alternative<Smallint>(column.type)
                                           || std::holds_alternative<Guid>(column.type);
                return canBeAssigned ? ", Light::PrimaryKey::AutoAssign"sv : ", Light::PrimaryKey::Manual"sv;
            }
            case PrimaryKey::AutoAssign:
                return ", Light::PrimaryKey::AutoAssign"sv;
            case PrimaryKey::Manual:
                return ", Light::PrimaryKey::Manual"sv;
            case PrimaryKey::No:
                return ""sv;
        }
        return ""sv;
    };

    auto const selfReferencing = [&](auto const& column) {
        if (column.isForeignKey)
        {
            auto const& foreignKey = GetForeignKey(column, table.foreignKeys);
            return foreignKey.primaryKey.table == foreignKey.foreignKey.table;
        }
        return false;
    };

    auto uniqueMemberNameBuilder = UniqueNameBuilder {};

    definition.structName = AliasTableName(table.name);
    definition.text << std::format("struct {} final\n", definition.structName);
    definition.text << std::format("{{\n");
    auto const databaseTable = _databaseTables.find(table.name);
    if (databaseTable != _databaseTables.end() || _config.makeAliases || definition.structName != table.name)
    {
        // A column may have the name of the constant.
        std::ignore = uniqueMemberNameBuilder.DeclareName("TableName");
        definition.text << std::format(
            "    static constexpr std::string_view TableName = {};\n\n",
            StringLiteral(databaseTable != _databaseTables.end() ? databaseTable->second.reference : table.name));
    }

    auto const tableName =
        SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = {}, .table = DatabaseTableName(table.name) };

    for (auto const& column: table.columns)
    {
        std::string type = MakeType(column,
                                    tableName.table,
                                    _config.forceUnicodeTextColumns,
                                    _config.unicodeTextColumnOverrides,
                                    _config.sqlFixedStringMaxSize);
        auto const memberName =
            MapColumnNameOverride(tableName, column.name) // NOLINT(bugprone-unchecked-optional-access)
                .or_else([&] { return std::optional { SanitizeName(FormatName(column.name, _config.formatType)) }; })
                .value();

        ++_numberOfColumnsListed;

        if (column.isForeignKey && !column.isPrimaryKey)
        {
            auto const& foreignKey = GetForeignKey(column, table.foreignKeys);
            if (foreignKey.primaryKey.columns.size() == 1 && AllowsBelongsTo(table, foreignKey)
                && !_plainForeignKeys.contains({ table.name, column.name }))
            {
                auto foreignTableName =
                    AliasTableName(foreignKey.primaryKey.table.table); // NOLINT(bugprone-unchecked-optional-access)
                auto const relationName =
                    MapColumnNameOverride(tableName, column.name) // NOLINT(bugprone-unchecked-optional-access)
                        .or_else([&] {
                            return std::optional { SanitizeName(
                                FormatName(StripSuffix(foreignKey.foreignKey.columns.at(0)), _config.formatType)) };
                        })
                        .value();
                auto const emittedName = uniqueMemberNameBuilder.DeclareName(relationName);
                auto const referencedMemberName =
                    ReferencedMemberName(foreignKey.primaryKey.table.table, foreignKey.primaryKey.columns.at(0));
                definition.text << std::format(
                    "    Light::BelongsTo<&{}{}{}> {}{};\n",
                    std::format("{}::{}", MarkedRecordName(foreignTableName), referencedMemberName),
                    aliasNameOrNullopt(foreignKey.foreignKey.columns.at(0)),
                    [&] {
                        if (column.isNullable)
                            return ", Light::SqlNullable::Null"sv;
                        else
                            return ""sv;
                    }(),
                    emittedName,
                    InitializerUnlessNamedLikeStruct(emittedName,
                                                     definition.structName,
                                                     column.isNullable ? OptionalMemberInitializer : std::string_view {}));
                definition.members.emplace_back(emittedName, column.name);
                // A self-reference needs no include: the referenced struct is the one being defined.
                if (!selfReferencing(column))
                    definition.requiredTables.emplace(std::move(foreignTableName));
                ++_numberOfForeignKeysListed;
                continue;
            }
            if (IsSingleColumn(foreignKey))
                _warningOnPlainForeignKey.push_back(foreignKey);
            else
                _warningOnUnsupportedMultiKeyForeignKey[foreignKey.foreignKey.table] = foreignKey;
        }

        if (column.isPrimaryKey)
        {
            auto const emittedName = uniqueMemberNameBuilder.DeclareName(memberName);
            definition.members.emplace_back(emittedName, column.name);
            definition.text << MakeDecimalPrecisionNote(column);
            definition.text << std::format(
                "    Light::Field<{}{}{}> {}{};",
                type,
                primaryKeyPart(column),
                aliasName(column.name),
                emittedName,
                InitializerUnlessNamedLikeStruct(emittedName, definition.structName, OptionalMemberInitializer));
            if (column.isForeignKey)
                definition.text << " // NB: This is also a foreign key";
            definition.text << "\n";
            continue;
        }

        // Fallback: Handle the column as a regular field.
        auto const emittedName = uniqueMemberNameBuilder.DeclareName(memberName);
        definition.members.emplace_back(emittedName, column.name);
        definition.text << MakeDecimalPrecisionNote(column);
        definition.text << std::format(
            "    Light::Field<{}{}> {}{};",
            type,
            aliasName(column.name),
            emittedName,
            InitializerUnlessNamedLikeStruct(emittedName, definition.structName, MemberInitializerFor(column)));
        if (column.isForeignKey)
            definition.text << std::format(" // NB: This is also a foreign key");
        definition.text << '\n';
    }

    for (SqlSchema::ForeignKeyConstraint const& foreignKey: table.externalForeignKeys)
    {
        // TODO: How to figure out if this is a HasOne or HasMany relation.
        (void) foreignKey; // TODO
    }

    // Inverse and through relations. These come after the columns because they are not columns: they
    // carry no storage of their own, and RecordColumnMember-based projections skip them.
    if (!relationPlan.empty())
        definition.text << '\n';

    for (auto const& relation: relationPlan)
    {
        auto const referencedStruct = AliasTableName(relation.referencedTable);
        auto const throughStruct = relation.throughTable.empty() ? std::string {} : AliasTableName(relation.throughTable);

        // The relation names the other record but must not include its header: the child already
        // includes this one, so including it back would be a cycle. A forward declaration is enough
        // because every relation stores its records indirectly.
        if (relation.referencedTable != table.name)
            definition.forwardDeclaredTables.emplace(referencedStruct);
        if (!throughStruct.empty() && relation.throughTable != table.name)
            definition.forwardDeclaredTables.emplace(throughStruct);

        // Reserved against member-name collisions before computing this relation's own member name
        // below: a member named identically to a forward-declared type it does not itself recurse into
        // would shadow that type for the rest of the class body - legal C++, but GCC's -Wchanges-meaning
        // (an error under -Werror) rejects it, and it is genuinely confusing besides. Self-references
        // are exempt: a member named after its own enclosing struct is unambiguous (the injected-class-
        // name already means the same thing), and that shape is already relied on elsewhere.
        if (relation.referencedTable != table.name)
            std::ignore = uniqueMemberNameBuilder.TryDeclareName(referencedStruct);
        if (!throughStruct.empty() && relation.throughTable != table.name)
            std::ignore = uniqueMemberNameBuilder.TryDeclareName(throughStruct);

        auto const memberName = uniqueMemberNameBuilder.DeclareName(
            SanitizeName(FormatName(StripSuffix(relation.memberName), _config.formatType)));

        // A relation is not a column, but the descriptor is the record's *member* list, not its column
        // list: RecordMemberCount reads Description<>::FieldCount whenever a specialization exists, so a
        // relation left out here is invisible to EnumerateRecordMembers - ConfigureRelationAutoLoading
        // then installs no loader and the first access throws SqlRequireLoadedError (#556). Column-only
        // consumers select members by the RecordColumnMember concept rather than by index, so the extra
        // entry costs them nothing. Reflection reports a relation's C++ member name where a column would
        // report its SQL name, so mirror that to keep both enumeration paths interchangeable.
        definition.members.emplace_back(memberName, memberName);

        auto const ownerSelector =
            relation.ownerSelectorRequired
                ? std::format(", Light::SqlRealName {{ {} }}", StringLiteral(relation.ownerForeignKeyColumn))
                : std::string {};

        switch (relation.kind)
        {
            case PlannedRelation::Kind::HasOne:
                // No HasOne type exists in the library, only HasOneThrough. Emit the collection form
                // and say why, rather than silently pretending the relation is scalar.
                definition.text << std::format("    // NOTE: {}.{} is uniquely indexed, so this relation holds at most\n"
                                               "    //       one record. Lightweight has no HasOne type, so it is "
                                               "emitted as a collection.\n",
                                               relation.referencedTable,
                                               relation.ownerForeignKeyColumn);
                [[fallthrough]];
            case PlannedRelation::Kind::HasMany:
                definition.text << std::format(
                    "    Light::HasMany<{}{}> {}{};\n",
                    MarkedRecordName(referencedStruct),
                    ownerSelector,
                    memberName,
                    InitializerUnlessNamedLikeStruct(memberName, definition.structName, OptionalMemberInitializer));
                break;

            case PlannedRelation::Kind::HasOneThrough:
            case PlannedRelation::Kind::HasManyThrough: {
                // Same selector formatting either way; only the template name differs by cardinality.
                auto const templateName =
                    relation.kind == PlannedRelation::Kind::HasOneThrough ? "HasOneThrough"sv : "HasManyThrough"sv;
                definition.text << std::format(
                    "    Light::{}<{}, Light::Through<{}>{}{}> {}{};\n",
                    templateName,
                    MarkedRecordName(referencedStruct),
                    MarkedRecordName(throughStruct),
                    ownerSelector,
                    relation.referencedSelectorRequired
                        ? std::format(", Light::SqlRealName {{ {} }}", StringLiteral(relation.referencedForeignKeyColumn))
                        : std::string {},
                    memberName,
                    InitializerUnlessNamedLikeStruct(memberName, definition.structName, OptionalMemberInitializer));
                break;
            }
        }

        ++_numberOfRelationsListed;
    }

    definition.text << "};\n\n";
}

void CxxModelPrinter::PrintReport()
{
    std::println();
    std::println("Summary");
    std::println("=======");
    std::println();
    std::println("Tables created          : {}", _definitions.size());
    std::println("Columns listed          : {}", _numberOfColumnsListed);
    std::println("Foreign keys considered : {}", _numberOfForeignKeysListed);
    std::println("Foreign keys ignored    : {}", _warningOnUnsupportedMultiKeyForeignKey.size());
    std::println("Inverse relations       : {}", _numberOfRelationsListed);

    if (!_warningOnSharedTableName.empty() && !_config.suppressWarnings)
    {
        std::println();
        std::println("Warning: The records of the following {} tables have another name than the table, because the "
                     "record of another one has that name.",
                     _warningOnSharedTableName.size());
        for (auto const& table: _warningOnSharedTableName)
            std::println("  {}", table);
    }

    if (!_warningOnUnsupportedMultiKeyForeignKey.empty() && !_config.suppressWarnings)
    {
        std::println();
        std::println("Warning: The database has {} following foreign keys having multiple columns, which is not supported.",
                     _warningOnUnsupportedMultiKeyForeignKey.size());
        for (auto const& fk: _warningOnUnsupportedMultiKeyForeignKey)
            std::println("  {} -> {}", fk.second.foreignKey, fk.second.primaryKey);
    }

    if (!_warningOnPlainForeignKey.empty() && !_config.suppressWarnings)
    {
        std::println();
        std::println(
            "Warning: The following {} foreign keys are plain fields without a relation, because they do not refer to a "
            "primary key declared before them, or would close a circle of tables that refer to each other.",
            _warningOnPlainForeignKey.size());
        for (auto const& foreignKey: _warningOnPlainForeignKey)
            std::println("  {} -> {}", foreignKey.foreignKey, foreignKey.primaryKey);
    }
}

std::string CxxModelPrinter::ToString(std::string_view modelNamespace)
{
    std::string result;
    for (auto const& [tableName, definition]: _definitions)
    {
        result += std::format("// file: {}.hpp\n", AliasTableName(tableName));
        result += HeaderFileForTheTable(modelNamespace, tableName);
    }
    return result;
}

std::string CxxModelPrinter::TableIncludes() const
{

    std::string result;
    for (auto const& [tableName, definition]: _definitions)
    {
        result += std::format("#include \"{}.hpp\"\n", AliasTableName(tableName));
    }
    return result;
}

std::string CxxModelPrinter::Example(SqlSchema::Table const& table) const
{
    std::stringstream exampleEntries;

    // The record may have another name than the table; see WithDistinctNames().
    auto const reference = SqlQueryFormatter::FormatTableName(table.schema, table.name);
    auto const renamed = std::ranges::find_if(
        _databaseTables, [&](auto const& databaseTable) { return databaseTable.second.reference == reference; });
    auto const tableName = AliasTableName(renamed != _databaseTables.end() ? renamed->first : table.name);

    // The keyword, as a function of the C library or a variable of the example may have the same name.
    exampleEntries << std::format("auto entries{0} = dm.Query<struct {0}>().First(10);\n", tableName);
    exampleEntries << std::format("for (auto const& entry: entries{})\n", tableName);
    exampleEntries << "{\n";
    exampleEntries << std::format("    std::println(\"{{}}\", Lightweight::DataMapper::Inspect(entry));\n");
    exampleEntries << "}\n";
    exampleEntries << "\n";

    return exampleEntries.str();
}

} // namespace Lightweight::Tools
