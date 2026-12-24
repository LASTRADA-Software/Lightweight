// SPDX-License-Identifier: Apache-2.0

#include "Environment.hpp"
#include "Utf8Path.hpp"

#include <cstddef>
#include <cstdlib>

#if defined(_WIN32)
    #include <string_view>
#else
    #include <sys/types.h>

    #include <pwd.h>
    #include <unistd.h>
#endif

namespace Lightweight::Config
{

std::optional<std::string> FindEnvironmentValue(std::string const& name)
{
#if defined(_WIN32)
    // The narrow environment is in the ANSI code page; everything the tools do with a value expects UTF-8.
    auto const wideName = PathFromUtf8(name).wstring();
    auto size = std::size_t {};
    if (_wgetenv_s(&size, nullptr, 0, wideName.c_str()) != 0 || size == 0)
        return std::nullopt;
    auto value = std::wstring(size, L'\0');
    if (_wgetenv_s(&size, value.data(), value.size(), wideName.c_str()) != 0 || size == 0)
        return std::nullopt;
    value.resize(size - 1); // size counts the terminating null
    return Utf8FromPath(std::filesystem::path { value });
#else
    auto const* const value = std::getenv(name.c_str());
    return value != nullptr ? std::optional { std::string { value } } : std::nullopt;
#endif
}

std::string EnvironmentValue(char const* name)
{
    return FindEnvironmentValue(name).value_or(std::string {});
}

std::filesystem::path HomeDirectory()
{
#if defined(_WIN32)
    return {};
#else
    if (auto const home = EnvironmentValue("HOME"); !home.empty())
        return home;
    if (passwd const* const user = getpwuid(getuid()); user != nullptr && user->pw_dir != nullptr)
        return user->pw_dir;
    return {};
#endif
}

} // namespace Lightweight::Config
