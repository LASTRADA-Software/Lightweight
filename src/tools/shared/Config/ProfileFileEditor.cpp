// SPDX-License-Identifier: Apache-2.0

#include "ProfileFileEditor.hpp"
#include "Utf8Path.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <thread>
#include <utility>

#include <yaml-cpp/yaml.h>

#if defined(_WIN32)
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <unistd.h>
#endif

namespace Lightweight::Config
{

namespace
{

    /// Bounded retry of the replacing rename (see EditConfigFile): 20 x 100 ms.
    inline constexpr int RenameAttempts = 20;

    /// Returned whenever an edit cannot be applied exactly; the file is never written then.
    inline constexpr std::string_view EditRefused =
        "the configuration file could not be edited exactly and was left unchanged; edit it by hand";
    inline constexpr auto RenameRetryDelay = std::chrono::milliseconds(100);

    /// Half-open byte range of a scalar in the source text.
    struct Extent
    {
        std::size_t begin = 0;
        std::size_t end = 0;
    };

    /// Parses YAML text, converting yaml-cpp exceptions into the error channel.
    std::expected<YAML::Node, std::string> Parse(std::string_view yaml)
    {
        try
        {
            return YAML::Load(std::string { yaml });
        }
        catch (YAML::Exception const& e)
        {
            return std::unexpected(std::format("cannot parse the configuration file: {}", e.what()));
        }
    }

    /// The line ending used by the file: CRLF if it appears anywhere, LF otherwise.
    std::string_view LineEnding(std::string_view yaml) noexcept
    {
        return yaml.contains("\r\n") ? std::string_view { "\r\n" } : std::string_view { "\n" };
    }

    /// Finds a mapping entry by key, returning (key node, value node).
    std::optional<std::pair<YAML::Node, YAML::Node>> FindEntry(YAML::Node const& map, std::string_view key)
    {
        if (!map.IsMap())
            return std::nullopt;
        for (auto const& entry: map)
            if (entry.first.IsScalar() && entry.first.Scalar() == key)
                return std::pair { entry.first, entry.second };
        return std::nullopt;
    }

    /// Mirrors ProfileStore's legacy detection: top-level connection keys and no `profiles` map.
    bool IsLegacyShape(YAML::Node const& root)
    {
        if (!root.IsMap() || FindEntry(root, "profiles"))
            return false;
        constexpr auto LegacyKeys =
            std::array { "PluginsDir", "ConnectionString", "Schema", "pluginsDir", "connectionString", "schema" };
        return std::ranges::any_of(LegacyKeys, [&](char const* key) { return FindEntry(root, key).has_value(); });
    }

    /// Extent of a double-quoted scalar starting at `begin` (which holds the opening quote).
    std::expected<Extent, std::string> DoubleQuotedExtent(std::string_view yaml, std::size_t begin)
    {
        auto index = begin + 1;
        while (index < yaml.size() && yaml[index] != '"')
            index += yaml[index] == '\\' ? 2 : 1;
        if (index >= yaml.size())
            return std::unexpected(std::string { "unterminated double-quoted value" });
        return Extent { .begin = begin, .end = index + 1 };
    }

    /// Extent of a single-quoted scalar starting at `begin`; `''` is an escaped quote.
    std::expected<Extent, std::string> SingleQuotedExtent(std::string_view yaml, std::size_t begin)
    {
        auto index = yaml.find('\'', begin + 1);
        while (index != std::string_view::npos && index + 1 < yaml.size() && yaml[index + 1] == '\'')
            index = yaml.find('\'', index + 2);
        if (index == std::string_view::npos)
            return std::unexpected(std::string { "unterminated single-quoted value" });
        return Extent { .begin = begin, .end = index + 1 };
    }

    /// Whether the plain scalar that started at `begin` ends before position `pos`.
    bool EndsPlainScalar(std::string_view yaml, std::size_t begin, std::size_t pos, bool inFlow) noexcept
    {
        auto const c = yaml[pos];
        auto const afterBlank = pos > begin && (yaml[pos - 1] == ' ' || yaml[pos - 1] == '\t');
        return c == '\n' || c == '\r' || (c == '#' && afterBlank) || (inFlow && (c == ',' || c == '}' || c == ']'));
    }

    /// Extent of a plain scalar: up to the line end, a comment, or (inside {...}) a
    /// flow indicator, without trailing blanks.
    Extent PlainExtent(std::string_view yaml, std::size_t begin, bool inFlow) noexcept
    {
        auto end = begin;
        while (end < yaml.size() && !EndsPlainScalar(yaml, begin, end, inFlow))
            ++end;
        while (end > begin && (yaml[end - 1] == ' ' || yaml[end - 1] == '\t'))
            --end;
        return Extent { .begin = begin, .end = end };
    }

    /// Source extent of the scalar that starts at `begin`. Block scalars are refused
    /// because replacing them would require reflowing the following lines.
    std::expected<Extent, std::string> ScalarExtent(std::string_view yaml, std::size_t begin, bool inFlow)
    {
        if (begin >= yaml.size())
            return std::unexpected(std::string { "value position is outside the file" });

        switch (yaml[begin])
        {
            case '|':
            case '>':
                return std::unexpected(std::string { "block scalars (| or >) cannot be rewritten in place" });
            case '"':
                return DoubleQuotedExtent(yaml, begin);
            case '\'':
                return SingleQuotedExtent(yaml, begin);
            case '&':
            case '*':
            case '!':
                return std::unexpected(
                    std::string { "values with YAML anchors, aliases or tags cannot be rewritten in place" });
            default:
                return PlainExtent(yaml, begin, inFlow);
        }
    }

    /// Replaces the scalar value node `value` with `replacement` (already quoted).
    std::expected<std::string, std::string> ReplaceScalar(std::string_view yaml,
                                                          YAML::Node const& value,
                                                          bool inFlow,
                                                          std::string_view replacement)
    {
        return ScalarExtent(yaml, static_cast<std::size_t>(value.Mark().pos), inFlow).transform([&](Extent extent) {
            auto edited = std::string { yaml };
            edited.replace(extent.begin, extent.end - extent.begin, replacement);
            return edited;
        });
    }

    /// Offset of the first character of the line containing `pos`.
    std::size_t LineStart(std::string_view yaml, std::size_t pos) noexcept
    {
        auto const newline = yaml.rfind('\n', pos == 0 ? 0 : pos - 1);
        return newline == std::string_view::npos || pos == 0 ? 0 : newline + 1;
    }

    /// Offset just past the line containing `pos` (including its line ending).
    std::size_t NextLineStart(std::string_view yaml, std::size_t pos) noexcept
    {
        auto const newline = yaml.find('\n', pos);
        return newline == std::string_view::npos ? yaml.size() : newline + 1;
    }

    /// Indentation width of the line starting at `lineStart`, or nullopt for blank lines.
    std::optional<std::size_t> Indentation(std::string_view yaml, std::size_t lineStart) noexcept
    {
        auto const lineEnd = yaml.find_first_of("\r\n", lineStart);
        auto const line =
            yaml.substr(lineStart, lineEnd == std::string_view::npos ? std::string_view::npos : lineEnd - lineStart);
        auto const firstContent = line.find_first_not_of(" \t");
        if (firstContent == std::string_view::npos)
            return std::nullopt;
        return firstContent;
    }

    /// Renders a profile block: a key line at `keyIndent` and fields at `fieldIndent`.
    /// The fields written for a new profile, in file order. A single table, so the text that is
    /// rendered and the document the edit is verified against cannot disagree about which fields exist.
    /// @param profile The profile to describe.
    /// @return Each field's key and a pointer to its value.
    std::array<std::pair<std::string_view, std::string const*>, 7> ProfileFields(NewProfile const& profile)
    {
        return { {
            { "connectionString", &profile.connectionString },
            { "dsn", &profile.dsn },
            { "uid", &profile.uid },
            { "schema", &profile.schema },
            { "pluginsDir", &profile.pluginsDir },
            { "backupDir", &profile.backupDir },
            { "password", &profile.password },
        } };
    }

    std::string RenderProfile(NewProfile const& profile,
                              std::size_t keyIndent,
                              std::size_t fieldIndent,
                              std::string_view eol)
    {
        auto out = std::format("{}{}:{}", std::string(keyIndent, ' '), QuoteYamlScalar(profile.name), eol);
        for (auto const& [key, value]: ProfileFields(profile))
            if (!value->empty())
                out += std::format("{}{}: {}{}", std::string(fieldIndent, ' '), key, QuoteYamlScalar(*value), eol);
        return out;
    }

    /// Removes the block of profile key `key` (its line plus all deeper-indented or blank lines
    /// that follow it, without trailing blank lines).
    std::string RemoveProfileBlock(std::string_view yaml, YAML::Node const& key)
    {
        auto const keyPos = static_cast<std::size_t>(key.Mark().pos);
        auto const keyColumn = static_cast<std::size_t>(key.Mark().column);
        auto const blockStart = LineStart(yaml, keyPos);
        auto blockEnd = NextLineStart(yaml, keyPos);
        auto scan = blockEnd;
        while (scan < yaml.size())
        {
            auto const indent = Indentation(yaml, scan);
            if (indent && *indent <= keyColumn)
                break;
            auto const next = NextLineStart(yaml, scan);
            if (indent)
                blockEnd = next; // only content lines extend the block; trailing blanks stay
            scan = next;
        }
        auto edited = std::string { yaml };
        edited.erase(blockStart, blockEnd - blockStart);
        return edited;
    }

    /// Inserts `profile` directly after the `profiles:` key line.
    std::string InsertAfterProfilesKey(std::string_view yaml,
                                       YAML::Node const& profilesKey,
                                       YAML::Node const& profilesValue,
                                       NewProfile const& profile,
                                       std::string_view eol)
    {
        auto const profilesColumn = static_cast<std::size_t>(profilesKey.Mark().column);
        auto childIndent = profilesColumn + 2;
        if (profilesValue.IsMap() && profilesValue.size() > 0)
            childIndent = static_cast<std::size_t>(profilesValue.begin()->first.Mark().column);
        auto const fieldIndent = childIndent + (childIndent - profilesColumn);

        auto edited = std::string { yaml };
        auto insertAt = NextLineStart(yaml, static_cast<std::size_t>(profilesKey.Mark().pos));
        if (insertAt == yaml.size() && !yaml.ends_with('\n'))
        {
            edited += eol;
            insertAt = edited.size();
        }
        edited.insert(insertAt, RenderProfile(profile, childIndent, fieldIndent, eol));
        return edited;
    }

} // namespace

std::string QuoteYamlScalar(std::string_view value)
{
    auto out = std::string { "\"" };
    for (auto const c: value)
    {
        switch (c)
        {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                    out += std::format("\\x{:02X}", static_cast<unsigned>(static_cast<unsigned char>(c)));
                else
                    out += c;
        }
    }
    out += '"';
    return out;
}

namespace
{

    /// The entry the reader takes the password from: the first spelling with a value, else the first one
    /// that can hold a value at all.
    std::optional<std::pair<YAML::Node, YAML::Node>> FindPassword(YAML::Node const& profile)
    {
        auto fallback = std::optional<std::pair<YAML::Node, YAML::Node>> {};
        for (auto const* const key: { "password", "Password" })
        {
            auto const entry = FindEntry(profile, key);
            if (!entry || !entry->second.IsScalar())
                continue;
            if (!entry->second.Scalar().empty())
                return entry;
            if (!fallback)
                fallback = entry;
        }
        return fallback;
    }

    /// Unverified password splice; see SetProfilePasswordText.
    std::expected<std::string, std::string> SetProfilePasswordTextImpl(std::string_view yaml, PasswordEdit const& edit)
    {
        auto const [profileName, newValue] = edit;
        auto const root = Parse(yaml);
        if (!root)
            return std::unexpected(root.error());

        auto const replacement = QuoteYamlScalar(newValue);
        if (IsLegacyShape(*root))
        {
            auto const password = FindPassword(*root);
            if (!password)
                return std::unexpected(std::format("profile '{}' has no password to replace", profileName));
            return ReplaceScalar(yaml, password->second, root->Style() == YAML::EmitterStyle::Flow, replacement);
        }

        auto const profiles = FindEntry(*root, "profiles");
        auto const profile = profiles ? FindEntry(profiles->second, profileName) : std::nullopt;
        if (!profile || !profile->second.IsMap())
            return std::unexpected(std::format("profile '{}' not found in the configuration file", profileName));

        auto const password = FindPassword(profile->second);
        if (!password)
            return std::unexpected(std::format("profile '{}' has no password to replace", profileName));

        return ReplaceScalar(yaml, password->second, profile->second.Style() == YAML::EmitterStyle::Flow, replacement)
            .transform_error([&](std::string const& error) {
                return std::format("cannot rewrite the password of profile '{}': {}", profileName, error);
            });
    }

    /// Unverified profile insertion; see AddProfileText.
    std::expected<std::string, std::string> AddProfileTextImpl(std::string_view yaml,
                                                               NewProfile const& profile,
                                                               ReplaceExisting replace)
    {
        auto const root = Parse(yaml);
        if (!root)
            return std::unexpected(root.error());
        auto const eol = LineEnding(yaml);

        if (IsLegacyShape(*root))
            return std::unexpected(std::string { "the configuration file uses the legacy single-profile format; convert it "
                                                 "to the 'profiles:' format first" });
        if (!root->IsNull() && !root->IsMap())
            return std::unexpected(std::string { "the configuration file is not a YAML mapping" });
        if (root->IsMap() && root->Style() == YAML::EmitterStyle::Flow)
            return std::unexpected(std::string { "flow-style ({...}) configuration files cannot be edited in place" });

        auto const profiles = FindEntry(*root, "profiles");
        if (!profiles)
        {
            auto edited = std::string { yaml };
            if (!edited.empty() && !edited.ends_with('\n'))
                edited += eol;
            edited += std::format("profiles:{}", eol);
            edited += RenderProfile(profile, 2, 4, eol);
            return edited;
        }

        auto const& [profilesKey, profilesValue] = *profiles;
        if (!profilesValue.IsNull() && !profilesValue.IsMap())
            return std::unexpected(std::string { "'profiles' must be a mapping" });

        if (profilesValue.IsMap() && profilesValue.Style() == YAML::EmitterStyle::Flow)
        {
            if (profilesValue.size() > 0)
                return std::unexpected(std::string { "flow-style ({...}) 'profiles' maps cannot be edited in place" });
            // `profiles: {}` — drop the empty braces and continue as for a bare `profiles:`.
            auto const valuePos = static_cast<std::size_t>(profilesValue.Mark().pos);
            auto const close = yaml.find('}', valuePos);
            auto start = valuePos;
            while (start > 0 && (yaml[start - 1] == ' ' || yaml[start - 1] == '\t'))
                --start;
            auto edited = std::string { yaml };
            edited.erase(start, close + 1 - start);
            return AddProfileTextImpl(edited, profile, replace);
        }

        if (auto const existing = FindEntry(profilesValue, profile.name))
        {
            if (replace == ReplaceExisting::No)
                return std::unexpected(std::format("profile '{}' already exists (use --force to replace it)", profile.name));
            auto const removed = RemoveProfileBlock(yaml, existing->first);
            if (!Parse(removed))
                return std::unexpected(std::string { EditRefused });
            return AddProfileTextImpl(removed, profile, ReplaceExisting::No);
        }

        return InsertAfterProfilesKey(yaml, profilesKey, profilesValue, profile, eol);
    }

    /// Unverified defaultProfile splice; see SetDefaultProfileText.
    std::expected<std::string, std::string> SetDefaultProfileTextImpl(std::string_view yaml, std::string_view profileName)
    {
        auto const root = Parse(yaml);
        if (!root)
            return std::unexpected(root.error());

        auto const replacement = QuoteYamlScalar(profileName);
        if (auto const current = FindEntry(*root, "defaultProfile"); current && current->second.IsScalar())
            return ReplaceScalar(yaml, current->second, root->Style() == YAML::EmitterStyle::Flow, replacement);

        return std::format("defaultProfile: {}{}{}", replacement, LineEnding(yaml), yaml);
    }

} // namespace

namespace
{

    inline constexpr std::string_view Utf8Bom = "\xEF\xBB\xBF";

    /// Structural equality of two YAML documents: same node kinds, same scalar
    /// text, same sequence order, same mapping entries in any order.
    bool NodesEqual(YAML::Node const& lhs, YAML::Node const& rhs)
    {
        if (lhs.Type() != rhs.Type())
            return false;
        switch (lhs.Type())
        {
            case YAML::NodeType::Scalar:
                return lhs.Scalar() == rhs.Scalar();
            case YAML::NodeType::Sequence:
                return lhs.size() == rhs.size()
                       && std::ranges::all_of(std::views::iota(std::size_t { 0 }, lhs.size()),
                                              [&](std::size_t i) { return NodesEqual(lhs[i], rhs[i]); });
            case YAML::NodeType::Map:
                return lhs.size() == rhs.size() && std::ranges::all_of(lhs, [&](auto const& entry) {
                           auto const other = FindEntry(rhs, entry.first.Scalar());
                           return other && NodesEqual(entry.second, other->second);
                       });
            default:
                return true;
        }
    }

    /// Applies an unverified text edit and accepts it only if the edited document
    /// equals the original with `expectChange` applied. Any byte-offset slip —
    /// multi-line scalars, document markers, unusual layouts — therefore ends in a
    /// clean refusal instead of a corrupted file. A UTF-8 BOM is set aside first
    /// (yaml-cpp's offsets do not count it) and restored afterwards.
    std::expected<std::string, std::string> VerifiedEdit(
        std::string_view yaml,
        std::function<std::expected<std::string, std::string>(std::string_view)> const& edit,
        std::function<void(YAML::Node&)> const& expectChange)
    {
        auto const bom = yaml.starts_with(Utf8Bom) ? Utf8Bom : std::string_view {};
        auto const body = yaml.substr(bom.size());

        auto const before = Parse(body);
        if (!before)
            return std::unexpected(before.error());
        auto edited = edit(body);
        if (!edited)
            return std::unexpected(std::move(edited.error()));

        auto expected = YAML::Clone(*before);
        expectChange(expected);
        auto const after = Parse(*edited);
        if (!after || !NodesEqual(expected, *after))
            return std::unexpected(std::string { EditRefused });
        return std::format("{}{}", bom, *edited);
    }

} // namespace

std::expected<std::string, std::string> SetProfilePasswordText(std::string_view yaml, PasswordEdit const& edit)
{
    return VerifiedEdit(
        yaml,
        [&](std::string_view body) { return SetProfilePasswordTextImpl(body, edit); },
        [&](YAML::Node& document) {
            auto profile = IsLegacyShape(document) ? document : document["profiles"][std::string { edit.profileName }];
            auto const password = FindPassword(profile);
            profile[password ? password->first.Scalar() : std::string { "password" }] = std::string { edit.newValue };
        });
}

std::expected<std::string, std::string> AddProfileText(std::string_view yaml,
                                                       NewProfile const& profile,
                                                       ReplaceExisting replace)
{
    return VerifiedEdit(
        yaml,
        [&](std::string_view body) { return AddProfileTextImpl(body, profile, replace); },
        [&](YAML::Node& document) {
            auto node = YAML::Node { YAML::NodeType::Map };
            for (auto const& [key, value]: ProfileFields(profile))
                if (!value->empty())
                    node[std::string { key }] = *value;
            document["profiles"][profile.name] = node;
        });
}

std::expected<std::string, std::string> SetDefaultProfileText(std::string_view yaml, std::string_view profileName)
{
    return VerifiedEdit(
        yaml,
        [&](std::string_view body) { return SetDefaultProfileTextImpl(body, profileName); },
        [&](YAML::Node& document) { document["defaultProfile"] = std::string { profileName }; });
}

namespace
{

    /// How a write treats an existing target.
    enum class WriteMode : std::uint8_t
    {
        /// Fail if the file exists (the temporary sibling).
        CreateNew,
        /// Truncate the existing file (the in-place fallback).
        TruncateExisting,
    };

#if defined(_WIN32)
    /// Closes a Win32 file handle.
    struct HandleCloser
    {
        void operator()(void* handle) const noexcept
        {
            ::CloseHandle(handle);
        }
    };

    /// Maps a Win32 error to an error code; access denied is the permission error the fallback keys on.
    std::error_code ErrorCodeFromWin32(DWORD error) noexcept
    {
        if (error == ERROR_ACCESS_DENIED)
            return std::make_error_code(std::errc::permission_denied);
        return std::error_code(static_cast<int>(error), std::system_category());
    }

    /// Writes `bytes` into `path` with the native API, so the failure's Win32 error is read
    /// immediately at the failing call instead of after unrelated library code has run.
    std::expected<void, ConfigWriteError> WriteFileBytes(std::filesystem::path const& path,
                                                         std::string_view bytes,
                                                         WriteMode mode)
    {
        auto const disposition = mode == WriteMode::CreateNew ? CREATE_NEW : TRUNCATE_EXISTING;
        auto const handle = ::CreateFileW(
            path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return std::unexpected(
                ConfigWriteError { .failure = WriteFailure::NotOpened, .code = ErrorCodeFromWin32(::GetLastError()) });
        auto const owner = std::unique_ptr<void, HandleCloser> { handle };

        while (!bytes.empty())
        {
            auto const chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size(), 1U << 20));
            auto written = DWORD { 0 };
            if (!::WriteFile(handle, bytes.data(), chunk, &written, nullptr))
                return std::unexpected(ConfigWriteError { .failure = WriteFailure::PartiallyWritten,
                                                          .code = ErrorCodeFromWin32(::GetLastError()) });
            bytes.remove_prefix(written);
        }
        return {};
    }
#else
    /// Closes a file descriptor.
    struct DescriptorCloser
    {
        int descriptor;

        explicit DescriptorCloser(int fd) noexcept:
            descriptor { fd }
        {
        }
        ~DescriptorCloser()
        {
            ::close(descriptor);
        }
        DescriptorCloser(DescriptorCloser const&) = delete;
        DescriptorCloser(DescriptorCloser&&) = delete;
        DescriptorCloser& operator=(DescriptorCloser const&) = delete;
        DescriptorCloser& operator=(DescriptorCloser&&) = delete;
    };

    /// Writes `bytes` into `path`. A new file is created readable by its owner only, because it can hold
    /// passwords from its first byte on.
    std::expected<void, ConfigWriteError> WriteFileBytes(std::filesystem::path const& path,
                                                         std::string_view bytes,
                                                         WriteMode mode)
    {
        auto const failure = [](WriteFailure kind) {
            return std::unexpected(ConfigWriteError {
                .failure = kind, .code = std::error_code(errno != 0 ? errno : EIO, std::generic_category()) });
        };
        auto const disposition = mode == WriteMode::CreateNew ? O_CREAT | O_EXCL : O_TRUNC;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) -- POSIX declares open() that way only
        auto const descriptor = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | disposition, S_IRUSR | S_IWUSR);
        if (descriptor < 0)
            return failure(WriteFailure::NotOpened);
        auto const owner = DescriptorCloser { descriptor };

        while (!bytes.empty())
        {
            auto const written = ::write(descriptor, bytes.data(), bytes.size());
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0)
                return failure(WriteFailure::PartiallyWritten);
            bytes.remove_prefix(static_cast<std::size_t>(written));
        }
        return {};
    }
#endif

    /// Whether `ec` means the directory (not the file) refused the write.
    bool IsPermissionError(std::error_code const& ec) noexcept
    {
        return ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted;
    }

    /// Writes `edited` into the existing `path` in place, restoring `original` if that fails.
    std::expected<void, std::string> WriteInPlace(std::filesystem::path const& path,
                                                  ConfigFileOps const& ops,
                                                  std::string_view original,
                                                  std::string_view edited)
    {
        auto const written = ops.overwriteInPlace(path, edited);
        if (written)
            return {};
        auto const* outcome = "the file was left unchanged";
        if (written.error().failure == WriteFailure::PartiallyWritten)
            outcome = ops.overwriteInPlace(path, original) ? "the original content was restored"
                                                           : "the original content could not be restored";
        return std::unexpected(
            std::format("cannot write {}: {}; {}", Utf8FromPath(path), written.error().code.message(), outcome));
    }

} // namespace

ConfigFileOps DefaultConfigFileOps()
{
    return ConfigFileOps {
        .writeNewFile = [](std::filesystem::path const& path,
                           std::string_view bytes) -> std::expected<void, std::error_code> {
            return WriteFileBytes(path, bytes, WriteMode::CreateNew).transform_error([](ConfigWriteError const& error) {
                return error.code;
            });
        },
        .overwriteInPlace = [](std::filesystem::path const& path,
                               std::string_view bytes) { return WriteFileBytes(path, bytes, WriteMode::TruncateExisting); },
    };
}

std::expected<void, std::string> EditConfigFile(std::filesystem::path const& path,
                                                ConfigTextTransform const& transform,
                                                ConfigFileOps const& ops)
{
    namespace fs = std::filesystem;
    std::error_code ec;

    auto original = std::string {};
    auto const exists = fs::exists(path, ec);
    if (exists)
    {
        if (!fs::is_regular_file(path, ec))
            return std::unexpected(std::format("{} is not a regular file", Utf8FromPath(path)));
        if ((fs::status(path, ec).permissions() & fs::perms::owner_write) == fs::perms::none)
            return std::unexpected(std::format("{} is read-only", Utf8FromPath(path)));
        auto in = std::ifstream(path, std::ios::binary);
        if (!in)
            return std::unexpected(std::format("cannot read {}", Utf8FromPath(path)));
        original.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    auto edited = transform(original);
    if (!edited)
        return std::unexpected(std::move(edited.error()));

    if (path.has_parent_path())
    {
        fs::create_directories(path.parent_path(), ec);
        if (ec)
            return std::unexpected(std::format("cannot create {}: {}", Utf8FromPath(path.parent_path()), ec.message()));
    }

    auto temp = path;
    temp += std::format(".tmp-{:08x}", std::random_device {}());
    if (auto const written = ops.writeNewFile(temp, *edited); !written)
    {
        fs::remove(temp, ec);
        if (exists && IsPermissionError(written.error()))
            return WriteInPlace(path, ops, original, *edited);
        return std::unexpected(std::format("cannot write {}: {}", Utf8FromPath(temp), written.error().message()));
    }
    if (exists)
        fs::permissions(temp, fs::status(path, ec).permissions(), ec);

    // Virus scanners and search indexers briefly hold freshly written files open
    // without delete sharing, so on Windows a replacing rename can fail with
    // "access denied" for a moment. Retry for a bounded time before giving up.
    for (auto const attempt: std::views::iota(0, RenameAttempts))
    {
        fs::rename(temp, path, ec);
        if (!ec || ec != std::errc::permission_denied || attempt + 1 == RenameAttempts)
            break;
        std::this_thread::sleep_for(RenameRetryDelay);
    }
    if (ec)
    {
        auto const message = ec.message();
        fs::remove(temp, ec);
        return std::unexpected(std::format("cannot replace {}: {}", Utf8FromPath(path), message));
    }
    return {};
}

} // namespace Lightweight::Config
