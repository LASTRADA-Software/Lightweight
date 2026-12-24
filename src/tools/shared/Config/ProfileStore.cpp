// SPDX-License-Identifier: Apache-2.0

#include "Environment.hpp"
#include "ProfileStore.hpp"
#include "Utf8Path.hpp"

#include <Lightweight/SqlConnectInfo.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <string>

#include <yaml-cpp/yaml.h>

#ifdef _WIN32
    // Must precede *any* Windows SDK header, not just <windows.h> itself: <shlobj.h> pulls in
    // windows.h internally, so defining these only in front of the explicit <windows.h> below
    // would already be too late to suppress its min/max macros.
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <shlobj.h>
    #include <windows.h>
#endif

namespace Lightweight::Config
{

SqlConnectInfo Profile::ToConnectInfo(std::string_view password) const
{
    if (!dsn.empty())
    {
        return SqlConnectionDataSource {
            .datasource = dsn,
            .username = uid,
            .password = std::string(password),
        };
    }
    // A raw connection string is honoured as it is; the user name and the resolved password are appended
    // only where it does not name one itself. Whole attribute names only (keys come back upper-cased): a
    // `pwd=` buried inside some other value, such as a database path, must not make the secret vanish.
    auto const attributes = ParseConnectionString(SqlConnectionString { connectionString });
    auto const namesOneOf = [&attributes](std::initializer_list<char const*> keys) {
        return std::ranges::any_of(keys, [&](char const* key) { return attributes.contains(key); });
    };

    auto extended = connectionString;
    auto const append = [&extended](std::string_view key, std::string_view value) {
        if (!extended.empty() && extended.back() != ';')
            extended.push_back(';');
        extended += std::format("{}={}", key, FormatConnectionStringValue(value));
    };
    if (!uid.empty() && !namesOneOf({ "UID", "USER", "USERNAME", "USER ID" }))
        append("UID", uid);
    if (!password.empty() && !namesOneOf({ "PWD", "PASSWORD" }))
        append("PWD", password);
    return SqlConnectionString { std::move(extended) };
}

std::filesystem::path ProfileStore::DefaultPath()
{
    if (auto const directory = EnvironmentValue(UserConfigDirectoryVariable); !directory.empty())
        return PathFromUtf8(directory) / "dbtool.yml";

#ifdef _WIN32
    wchar_t path[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, path)))
        return std::filesystem::path(path) / "dbtool" / "dbtool.yml";
    return "dbtool.yml";
#else
    if (auto const xdg = EnvironmentValue("XDG_CONFIG_HOME"); !xdg.empty())
        return std::filesystem::path(xdg) / "dbtool" / "dbtool.yml";

    if (auto const home = HomeDirectory(); !home.empty())
        return home / ".config" / "dbtool" / "dbtool.yml";

    return "dbtool.yml";
#endif
}

namespace
{

    /// Reads a text value. A key without a value (YAML null, whose text would be "null") counts as missing.
    /// @param node The mapping that holds the key.
    /// @param keys The accepted spellings of the key; the first one with a value wins.
    /// @return The text, empty when no spelling has a value.
    /// @throws YAML::Exception if the value is a list or a mapping.
    std::string TextOrEmpty(YAML::Node const& node, std::initializer_list<char const*> keys)
    {
        for (auto const* const key: keys)
            if (auto const value = node[key]; value && !value.IsNull())
                if (auto text = value.as<std::string>(); !text.empty())
                    return text;
        return {};
    }

    /// Attempts to parse a Profile from a YAML mapping. Unknown keys are ignored; the capitalised
    /// spellings are the ones of the old single-profile format.
    /// @throws YAML::Exception if a value is a list or a mapping.
    Profile ProfileFromYaml(std::string name, YAML::Node const& node)
    {
        return Profile {
            .name = std::move(name),
            .pluginsDir = PathFromUtf8(TextOrEmpty(node, { "pluginsDir", "PluginsDir" })),
            .schema = TextOrEmpty(node, { "schema", "Schema" }),
            .dsn = TextOrEmpty(node, { "dsn" }),
            .connectionString = TextOrEmpty(node, { "connectionString", "ConnectionString" }),
            .uid = TextOrEmpty(node, { "uid" }),
            .secretRef = TextOrEmpty(node, { "secretRef" }),
            .password = TextOrEmpty(node, { "password", "Password" }),
            .backupDir = PathFromUtf8(TextOrEmpty(node, { "backupDir" })),
        };
    }

    /// Parses `defaultPluginsDir`: a single string or a list of strings.
    std::expected<std::vector<std::filesystem::path>, std::string> ParseDefaultPluginsDir(YAML::Node const& node,
                                                                                          std::filesystem::path const& path)
    {
        auto const error = [&] {
            return std::unexpected(
                std::format("defaultPluginsDir in {} must be a string or a list of strings", path.string()));
        };
        if (node.IsNull())
            return std::vector<std::filesystem::path> {};
        if (node.IsScalar())
            return std::vector<std::filesystem::path> { PathFromUtf8(node.as<std::string>()) };
        if (!node.IsSequence())
            return error();

        auto dirs = std::vector<std::filesystem::path> {};
        for (auto const& item: node)
        {
            if (!item.IsScalar())
                return error();
            dirs.push_back(PathFromUtf8(item.as<std::string>()));
        }
        return dirs;
    }

    /// Writes one profile as a YAML mapping entry; empty fields are omitted.
    void EmitProfile(YAML::Emitter& out, Profile const& p)
    {
        out << YAML::Key << p.name << YAML::Value << YAML::BeginMap;
        auto const emit = [&out](char const* key, std::string const& value) {
            if (!value.empty())
                out << YAML::Key << key << YAML::Value << value;
        };
        emit("pluginsDir", Utf8FromPath(p.pluginsDir));
        emit("backupDir", Utf8FromPath(p.backupDir));
        emit("schema", p.schema);
        emit("dsn", p.dsn);
        emit("connectionString", p.connectionString);
        emit("uid", p.uid);
        emit("secretRef", p.secretRef);
        if (!p.password.empty())
            out << YAML::Key << "password" << YAML::Value << YAML::DoubleQuoted << p.password;
        out << YAML::EndMap;
    }

    /// Rejects field combinations that make a profile ambiguous.
    std::expected<void, std::string> ValidateProfile(Profile const& p)
    {
        if (!p.dsn.empty() && !p.connectionString.empty())
            return std::unexpected(std::format("profile '{}' sets both 'dsn' and 'connectionString'; pick one", p.name));
        if (!p.password.empty() && !p.secretRef.empty())
            return std::unexpected(std::format("profile '{}' sets both 'password' and 'secretRef'; pick one", p.name));
        // An inline PWD would win over `password` at connect time, so the field would
        // be silently ignored — and then encrypted as if it had been verified.
        if (!p.password.empty() && !p.connectionString.empty())
        {
            auto const attributes = ParseConnectionString(SqlConnectionString { p.connectionString });
            if (attributes.contains("PWD") || attributes.contains("PASSWORD"))
                return std::unexpected(
                    std::format("profile '{}' sets 'password' and a PWD in 'connectionString'; keep only one", p.name));
        }
        return {};
    }

    /// True when the YAML document looks like the old single-profile schema
    /// (top-level PluginsDir/ConnectionString/Schema keys, no `profiles` map).
    bool LooksLikeLegacyShape(YAML::Node const& root)
    {
        if (root["profiles"])
            return false;
        return root["PluginsDir"] || root["ConnectionString"] || root["Schema"] || root["pluginsDir"]
               || root["connectionString"] || root["schema"];
    }

} // namespace

std::expected<ProfileStore, std::string> ProfileStore::LoadOrDefault(std::filesystem::path path)
{
    if (path.empty())
        path = DefaultPath();

    if (!std::filesystem::exists(path))
        return ProfileStore {}; // empty store is valid

    return ReadConfigFile(path).and_then([&path](std::string const& content) { return Parse(content, path); });
}

std::expected<std::string, std::string> ReadConfigFile(std::filesystem::path const& path)
{
    std::ifstream in { path, std::ios::binary };
    if (!in)
        return std::unexpected { "cannot read " + path.string() };
    std::ostringstream content;
    content << in.rdbuf();
    if (in.bad())
        return std::unexpected { "error reading " + path.string() };
    return std::move(content).str();
}

std::expected<ProfileStore, std::string> ProfileStore::Parse(std::string_view yaml, std::filesystem::path const& origin)
{
    auto const& path = origin;
    // yaml-cpp reports a syntax error and a value of the wrong type (such as a list for `schema`) by throwing.
    try
    {
        auto const root = YAML::Load(std::string { yaml });
        ProfileStore store;

        if (auto const n = root["root"])
        {
            try
            {
                store._isRoot = n.as<bool>();
            }
            catch (YAML::Exception const&)
            {
                return std::unexpected(std::format("invalid 'root' in {}: expected true or false", path.string()));
            }
        }

        if (LooksLikeLegacyShape(root))
        {
            // Translate to a single "default" profile preserving behaviour.
            Profile p = ProfileFromYaml("default", root);
            if (auto valid = ValidateProfile(p); !valid)
                return std::unexpected(std::move(valid.error()));
            store.Upsert(std::move(p));
            store.SetDefault("default");
            return store;
        }

        store._defaultProfile = TextOrEmpty(root, { "defaultProfile" });

        if (auto n = root["defaultPluginsDir"])
        {
            auto dirs = ParseDefaultPluginsDir(n, path);
            if (!dirs)
                return std::unexpected(std::move(dirs.error()));
            store._defaultPluginsDir = std::move(*dirs);
        }

        // A blank `defaultBackupDir:` (YAML null) means "none".
        if (auto n = root["defaultBackupDir"]; n && n.IsScalar())
            store._defaultBackupDir = PathFromUtf8(n.as<std::string>());

        auto profiles = root["profiles"];
        if (!profiles || !profiles.IsMap())
            return store;

        for (auto const& kv: profiles)
        {
            auto const name = kv.first.as<std::string>();
            if (!kv.second.IsMap())
                return std::unexpected(std::format("profile '{}' in {} is not a mapping", name, path.string()));

            Profile p = ProfileFromYaml(name, kv.second);

            if (auto valid = ValidateProfile(p); !valid)
                return std::unexpected(std::move(valid.error()));

            store.Upsert(std::move(p));
        }

        return store;
    }
    catch (YAML::Exception const& e)
    {
        return std::unexpected(std::format("failed to parse {}: {}", path.string(), e.what()));
    }
}

std::expected<void, std::string> ProfileStore::Save(std::filesystem::path path) const
{
    if (path.empty())
        path = DefaultPath();

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec)
        return std::unexpected(std::format("failed to create {}: {}", path.parent_path().string(), ec.message()));

    YAML::Emitter out;
    out << YAML::BeginMap;
    if (!_defaultProfile.empty())
        out << YAML::Key << "defaultProfile" << YAML::Value << _defaultProfile;
    if (!_defaultPluginsDir.empty())
    {
        out << YAML::Key << "defaultPluginsDir" << YAML::Value;
        if (_defaultPluginsDir.size() == 1)
        {
            // Scalar form keeps the YAML file backward-compatible with older
            // readers and with hand-written single-directory configs.
            out << _defaultPluginsDir.front().string();
        }
        else
        {
            out << YAML::BeginSeq;
            for (auto const& dir: _defaultPluginsDir)
                out << dir.string();
            out << YAML::EndSeq;
        }
    }

    if (!_defaultBackupDir.empty())
        out << YAML::Key << "defaultBackupDir" << YAML::Value << Utf8FromPath(_defaultBackupDir);

    out << YAML::Key << "profiles" << YAML::Value << YAML::BeginMap;
    for (auto const& p: _profiles)
    {
        EmitProfile(out, p);
    }
    out << YAML::EndMap;
    out << YAML::EndMap;

    std::ofstream os(path, std::ios::binary | std::ios::trunc);
    if (!os)
        return std::unexpected(std::format("failed to open {} for writing", path.string()));
    os << out.c_str();
    if (!os)
        return std::unexpected(std::format("failed to write {}", path.string()));

    return {};
}

Profile const* ProfileStore::Find(std::string_view name) const noexcept
{
    auto it = std::ranges::find_if(_profiles, [&](Profile const& p) { return p.name == name; });
    return it == _profiles.end() ? nullptr : &*it;
}

Profile const* ProfileStore::Default() const noexcept
{
    if (!_defaultProfile.empty())
        if (Profile const* p = Find(_defaultProfile))
            return p;
    return _profiles.empty() ? nullptr : &_profiles.front();
}

void ProfileStore::Upsert(Profile profile)
{
    auto it = std::ranges::find_if(_profiles, [&](Profile const& p) { return p.name == profile.name; });
    if (it == _profiles.end())
        _profiles.push_back(std::move(profile));
    else
        *it = std::move(profile);
}

bool ProfileStore::Remove(std::string_view name)
{
    auto it = std::ranges::find_if(_profiles, [&](Profile const& p) { return p.name == name; });
    if (it == _profiles.end())
        return false;
    _profiles.erase(it);
    if (_defaultProfile == name)
        _defaultProfile.clear();
    return true;
}

} // namespace Lightweight::Config
