// SPDX-License-Identifier: Apache-2.0

#include "../../Config/Environment.hpp"
#include "EnvBackend.hpp"

#include <Lightweight/AsciiCase.hpp>

#include <stdexcept>
#include <string>

namespace Lightweight::Secrets
{

std::optional<std::string> EnvBackend::Read(std::string_view key)
{
    return Config::FindEnvironmentValue(std::string { key });
}

void EnvBackend::Write(std::string_view /*key*/, std::string_view /*value*/)
{
    throw std::runtime_error("env: secret backend is read-only; use a file or keychain backend instead");
}

void EnvBackend::Erase(std::string_view /*key*/)
{
    throw std::runtime_error("env: secret backend is read-only; use a file or keychain backend instead");
}

std::string EnvBackend::EnvVarForProfile(std::string_view profileName)
{
    std::string result;
    result.reserve(std::string_view("LIGHTWEIGHT__PWD").size() + profileName.size());
    result.append("LIGHTWEIGHT_");
    for (char const c: profileName)
    {
        if (c == '-' || c == '.' || c == '/' || c == ' ')
            result.push_back('_');
        else
            result.push_back(detail::ToAsciiUpper(c));
    }
    result.append("_PWD");
    return result;
}

} // namespace Lightweight::Secrets
