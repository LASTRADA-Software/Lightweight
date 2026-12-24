// SPDX-License-Identifier: Apache-2.0

// Regression tests for the profile and secret findings of the bug review (#732). The number in a test's comment is
// the finding's.

#include "ScopedEnvironmentVariable.hpp"
#include "UniqueTempPath.hpp"

#include <Lightweight/SqlConnectInfo.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <Config/ProfileAdd.hpp>
#include <Config/ProfilePassword.hpp>
#include <Config/ProfileStore.hpp>
#include <Secrets/ProfileCipher.hpp>
#include <Secrets/SecretResolver.hpp>
#include <Secrets/backends/FileBackend.hpp>

namespace fs = std::filesystem;
namespace Cfg = Lightweight::Config;
namespace Secrets = Lightweight::Secrets;

namespace
{

Secrets::ProfileCipher const& DevCipher()
{
    static auto const cipher = Secrets::ProfileCipher { { Secrets::DevKey() }, Secrets::DevKeyPolicy::Allow };
    return cipher;
}

/// A directory of a test's own, removed on scope exit.
class ScratchDirectory
{
  public:
    ScratchDirectory():
        path { UniqueTempPath("lightweight-profiles-regression") }
    {
        fs::create_directories(path);
    }
    ~ScratchDirectory()
    {
        auto ec = std::error_code {};
        fs::remove_all(path, ec);
    }
    ScratchDirectory(ScratchDirectory const&) = delete;
    ScratchDirectory(ScratchDirectory&&) = delete;
    ScratchDirectory& operator=(ScratchDirectory const&) = delete;
    ScratchDirectory& operator=(ScratchDirectory&&) = delete;

    /// Writes @p content to @p name and returns the file's path.
    [[nodiscard]] fs::path Write(std::string_view name, std::string_view content) const
    {
        std::ofstream { path / name, std::ios::binary } << content;
        return path / name;
    }

    fs::path path; ///< The directory.
};

[[nodiscard]] std::string ReadAll(fs::path const& path)
{
    auto file = std::ifstream { path, std::ios::binary };
    return { std::istreambuf_iterator<char> { file }, std::istreambuf_iterator<char> {} };
}

/// Adds profile "new" with @p connectionString and @p password to @p file and returns the password it resolves to.
[[nodiscard]] std::string AddedPassword(fs::path const& file, std::string connectionString, std::string password)
{
    auto const added = Cfg::AddProfileToFile(file,
                                             Cfg::ProfileRequest { .name = "new",
                                                                   .connectionString = std::move(connectionString),
                                                                   .dsn = {},
                                                                   .uid = {},
                                                                   .schema = {},
                                                                   .pluginsDir = {},
                                                                   .password = std::move(password),
                                                                   .backupDir = {} },
                                             Cfg::ReplaceExisting::No,
                                             Cfg::MakeDefault::No,
                                             DevCipher());
    INFO((added ? std::string { "added" } : added.error()));
    REQUIRE(added.has_value());
    auto const store = Cfg::ProfileStore::LoadOrDefault(file);
    INFO((store ? std::string { "loaded" } : store.error()));
    REQUIRE(store.has_value());
    auto const* const profile = store->Find("new");
    REQUIRE(profile != nullptr);
    auto const resolved = Cfg::ResolveProfilePassword(*profile, DevCipher(), Secrets::SecretResolver {});
    REQUIRE(resolved.has_value());
    return resolved->value;
}

} // namespace

// Finding 42
TEST_CASE("add-profile with an empty PWD writes a file that loads", "[profile-add][regression]")
{
    auto const directory = ScratchDirectory {};
    CHECK(AddedPassword(directory.path / "dbtool.yml", "DRIVER=SQLite3;Database=a.db;PWD=", "given") == "given");
}

// Finding 175
TEST_CASE("add-profile stores no password in clear text", "[profile-add][regression]")
{
    auto const directory = ScratchDirectory {};
    auto const file = directory.path / "dbtool.yml";
    CHECK(AddedPassword(file, "DRIVER=SQLite3;Database=a.db;PWD=clearly-secret;Password=", "") == "clearly-secret");
    CHECK_FALSE(ReadAll(file).contains("clearly-secret"));
}

// Finding 61
TEST_CASE("A profile's uid is added to its connection string", "[ProfileStore][regression]")
{
    auto const text = [](std::string_view connectionString) {
        auto profile = Cfg::Profile {};
        profile.connectionString = connectionString;
        profile.uid = "deploy";
        return std::get<Lightweight::SqlConnectionString>(profile.ToConnectInfo("pw")).value;
    };
    auto const added = Lightweight::ParseConnectionString(Lightweight::SqlConnectionString { text("DRIVER=x;Server=h") });
    CHECK(added.at("UID") == "deploy");
    CHECK(added.at("PWD") == "pw");
    CHECK_FALSE(text("DRIVER=x;UID=sa").contains("deploy"));
}

// Finding 62
TEST_CASE("A value of the wrong YAML type is an error, not an exception", "[ProfileStore][regression]")
{
    for (auto const* const line: { "schema: [a, b]", "uid: {a: b}", "connectionString: [x]", "pluginsDir: {a: b}" })
    {
        CAPTURE(line);
        auto const yaml = std::format("profiles:\n  p:\n    {}\n", line);
        CHECK_NOTHROW([&] {
            CHECK_FALSE(Cfg::ProfileStore::Parse(yaml, "dbtool.yml").has_value());
        }());
    }
}

// Finding 76
TEST_CASE("A blank key means none", "[ProfileStore][regression]")
{
    auto const store = Cfg::ProfileStore::Parse(
        "profiles:\n  p:\n    dsn:\n    uid:\n    schema:\n    pluginsDir:\n    connectionString: DRIVER=SQLite3\n",
        "dbtool.yml");
    INFO((store ? std::string { "loaded" } : store.error()));
    REQUIRE(store.has_value());
    auto const* const profile = store->Find("p");
    REQUIRE(profile != nullptr);
    CHECK(profile->dsn.empty());
    CHECK(profile->uid.empty());
    CHECK(profile->schema.empty());
    CHECK(profile->pluginsDir.empty());
}

// Finding 75
TEST_CASE("secretRef file:<path> reads the named file", "[SecretResolver][regression]")
{
    auto const directory = ScratchDirectory {};
    auto const file = directory.Write("secret.txt", "from the file\n");
    auto resolver = Secrets::SecretResolver {};
    resolver.RegisterBackend(std::make_shared<Secrets::FileBackend>(directory.path / "credentials"));
    auto const secret = resolver.Resolve("file:" + file.string(), "p");
    REQUIRE(secret.has_value());
    CHECK(*secret == "from the file");
}

// Finding 176
TEST_CASE("A password under the key Password is encrypted", "[ProfilePassword][regression]")
{
    auto const directory = ScratchDirectory {};
    auto const file = directory.Write("dbtool.yml", "profiles:\n  p:\n    dsn: W\n    Password: clearly-secret\n");
    auto const store = Cfg::ProfileStore::LoadOrDefault(file);
    REQUIRE(store.has_value());
    auto const upgraded = Cfg::UpgradePlaintextPassword(file, *store->Find("p"), DevCipher());
    INFO((upgraded ? std::string { "upgraded" } : upgraded.error()));
    REQUIRE(upgraded.has_value());
    CHECK_FALSE(ReadAll(file).contains("clearly-secret"));
    auto const reloaded = Cfg::ProfileStore::LoadOrDefault(file);
    REQUIRE(reloaded.has_value());
    CHECK(Cfg::ResolveProfilePassword(*reloaded->Find("p"), DevCipher(), Secrets::SecretResolver {})->value
          == "clearly-secret");
}

#if !defined(_WIN32)
// Finding 174
TEST_CASE("A new dbtool.yml is readable by its owner only", "[profile-add][regression]")
{
    auto const directory = ScratchDirectory {};
    auto const file = directory.path / "dbtool.yml";
    (void) AddedPassword(file, "DRIVER=SQLite3;Database=a.db", "x");
    CHECK((fs::status(file).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
}

// Finding 177
TEST_CASE("Without HOME no credentials file of the working directory is read", "[SecretResolver][regression]")
{
    auto const directory = ScratchDirectory {};
    auto const planted = directory.Write("Lightweight-credentials", "regression-key=planted\n");
    fs::permissions(planted, fs::perms::owner_read | fs::perms::owner_write);
    auto const home = ScopedEnvironmentVariable { "HOME", "" };
    auto const xdg = ScopedEnvironmentVariable { "XDG_CONFIG_HOME", "" };
    auto const previous = fs::current_path();
    fs::current_path(directory.path);
    auto const secret = Secrets::MakeNonInteractiveResolver().Resolve("file:regression-key", "p");
    fs::current_path(previous);
    CHECK(secret.value_or("") != "planted");
}
#endif
