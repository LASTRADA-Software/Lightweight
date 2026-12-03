// SPDX-License-Identifier: Apache-2.0

#include "SqlConnectInfo.hpp"

#include <format>
#include <ranges>
#include <string>
#include <string_view>
#include <variant>

namespace Lightweight
{

namespace
{
    struct Sanitizer
    {
        // The ODBC alternatives (a data source, a connection string), which exist only with the ODBC driver: the
        // connection string, or the one a data source flattens to, with every password masked.
        template <typename Info>
        std::string operator()(Info const& info) const
        {
            if constexpr (requires { info.ToConnectionString(); })
                return info.ToConnectionString().Sanitized();
            else
                return info.Sanitized();
        }

        std::string operator()(SqliteConnectInfo const& sqlite) const
        {
            return std::format("sqlite3:{}", sqlite.database);
        }
    };
} // namespace

std::string Sanitized(SqlConnectInfo const& info)
{
    return std::visit(Sanitizer {}, info);
}

namespace
{
    /// @return Whether the @c file: URI @p uri opens a private in-memory (or temporary) database: its path is
    ///         empty (a private temporary database, whatever its @c cache says), or its path is @c ":memory:" or
    ///         its @c mode is @c memory, and its @c cache is not @c shared. As in
    ///         SQLite, the last occurrence of a parameter wins and a @c #fragment ends the query; names and
    ///         values are compared without percent-decoding.
    bool IsPrivateInMemoryUri(std::string_view uri) noexcept
    {
        constexpr auto Scheme = std::string_view { "file:" }; // matched case-sensitively, as SQLite does
        if (!uri.starts_with(Scheme))
            return false;
        auto rest = uri.substr(Scheme.size());
        rest = rest.substr(0, rest.find('#'));
        auto const queryStart = rest.find('?');
        auto const path = rest.substr(0, queryStart);
        auto const query = queryStart == std::string_view::npos ? std::string_view {} : rest.substr(queryStart + 1);

        auto mode = std::string_view {};
        auto cache = std::string_view {};
        for (auto const parameter: query | std::views::split('&'))
        {
            auto const text = std::string_view { parameter.begin(), parameter.end() };
            if (text.starts_with("mode="))
                mode = text.substr(5);
            else if (text.starts_with("cache="))
                cache = text.substr(6);
        }
        if (path.empty())
            return true; // SQLite ignores shared cache for the empty path
        return (path == ":memory:" || mode == "memory") && cache != "shared";
    }
} // namespace

bool IsPrivateInMemoryDatabase(SqlConnectInfo const& info) noexcept
{
    auto const* sqlite = std::get_if<SqliteConnectInfo>(&info);
    if (!sqlite)
        return false;
    if (sqlite->database.empty() || sqlite->database == ":memory:")
        return true;
    if ((sqlite->flags & SqliteOpenFlags::Uri) != SqliteOpenFlags::Uri)
        return false;
    return IsPrivateInMemoryUri(sqlite->database);
}

} // namespace Lightweight
