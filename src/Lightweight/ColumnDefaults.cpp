// SPDX-License-Identifier: Apache-2.0

#include "AsciiCase.hpp"
#include "ColumnDefaults.hpp"
#include "DataBinder/SqlDynamicNumeric.hpp"
#include "DataBinder/UnicodeConverter.hpp"
#include "Utils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace Lightweight::detail
{

using namespace SqlColumnTypeDefinitions;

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
            expression = TrimAsciiWhitespace(expression);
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
        auto spelling = ToAsciiLower(value);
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
            auto const* const timestamp = std::get_if<Timestamp>(&type);
            if (meaning == CommonDefault::CurrentTimestamp && timestamp && timestamp->withTimeZone)
                return CommonDefault::CurrentZonedTimestamp;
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
        auto const lower = ToAsciiLower(value);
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
        if (literal.starts_with('\'') && !IsAscii(literal) && target.DistinguishesNarrowAndWideText())
            literal.insert(literal.begin(), 'N');
        return literal;
    }

    /// Reads a binary literal of any of the databases: `0x12AB`, `X'12AB'`, `'\x12AB'` and `E'\\x12AB'`.
    /// @param literal The literal.
    /// @return The bytes; nothing if it is no such literal.
    std::optional<std::vector<std::uint8_t>> ParseBinaryLiteral(std::string_view literal)
    {
        constexpr auto QuotedOpenings = std::to_array<std::string_view>({ "X'", "x'", "'\\x", "E'\\\\x", "e'\\\\x" });
        auto digits = std::optional<std::string_view> {};
        if (literal.starts_with("0x") || literal.starts_with("0X"))
            digits = literal.substr(2);
        for (auto const opening: QuotedOpenings)
            if (literal.size() > opening.size() && literal.starts_with(opening) && literal.ends_with('\''))
                digits = literal.substr(opening.size(), literal.size() - opening.size() - 1);
        if (!digits || digits->size() % 2 != 0)
            return std::nullopt;
        auto bytes = std::vector<std::uint8_t> {};
        bytes.reserve(digits->size() / 2);
        for (auto const position: std::views::iota(std::size_t { 0 }, digits->size() / 2))
        {
            auto const pair = digits->substr(position * 2, 2);
            auto byte = std::uint8_t {};
            auto const [end, error] = std::from_chars(pair.data(), pair.data() + pair.size(), byte, 16);
            if (error != std::errc {} || end != pair.data() + pair.size())
                return std::nullopt;
            bytes.push_back(byte);
        }
        return bytes;
    }

    /// Whether a text has the form of a pattern, in which `0` stands for a digit and everything else for itself.
    bool HasForm(std::string_view text, std::string_view pattern)
    {
        return std::ranges::equal(
            text, pattern, [](char c, char form) { return form == '0' ? c >= '0' && c <= '9' : c == form; });
    }

    /// Writes a time of day with the fraction a bound one is stored with.
    /// @param time `hh:mm`, `hh:mm:ss` or `hh:mm:ss.f...`
    /// @return `hh:mm:ss.fff`, with more digits if they are not zero; nothing if it is no such time.
    std::optional<std::string> CompleteTime(std::string_view time)
    {
        constexpr auto MinutesForm = std::string_view { "00:00" };
        constexpr auto SecondsForm = std::string_view { "00:00:00" };
        constexpr auto FractionDigits = std::size_t { 3 };
        if (HasForm(time, MinutesForm))
            return std::format("{}:00.000", time);
        if (!HasForm(time.substr(0, SecondsForm.size()), SecondsForm))
            return std::nullopt;
        auto fraction = std::string { time.substr(SecondsForm.size()) };
        if (fraction.empty())
            fraction = ".";
        auto const isNumber =
            std::ranges::all_of(fraction | std::views::drop(1), [](char c) { return c >= '0' && c <= '9'; });
        if (fraction.front() != '.' || !isNumber)
            return std::nullopt;
        while (fraction.size() > FractionDigits + 1 && fraction.back() == '0')
            fraction.pop_back();
        fraction.resize(std::max(fraction.size(), FractionDigits + 1), '0');
        return std::format("{}{}", time.substr(0, SecondsForm.size()), fraction);
    }
} // namespace

std::optional<std::string> CanonicalTemporalLiteral(SqlColumnTypeDefinition const& type, std::string_view literal)
{
    auto const isDate = std::holds_alternative<Date>(type);
    auto const* const timestamp = std::get_if<Timestamp>(&type);
    auto const isDateTime = std::holds_alternative<DateTime>(type) || (timestamp && !timestamp->withTimeZone);
    if (literal.starts_with('N'))
        literal.remove_prefix(1);
    if ((!isDate && !isDateTime) || literal.size() < 2 || literal.front() != '\'' || literal.back() != '\'')
        return std::nullopt;
    auto const text = literal.substr(1, literal.size() - 2);

    constexpr auto CompactForm = std::string_view { "00000000" };
    constexpr auto DashedForm = std::string_view { "0000-00-00" };
    auto date = std::string {};
    auto rest = std::string_view {};
    if (HasForm(text.substr(0, DashedForm.size()), DashedForm))
    {
        date = text.substr(0, DashedForm.size());
        rest = text.substr(DashedForm.size());
    }
    else if (HasForm(text.substr(0, CompactForm.size()), CompactForm))
    {
        date = std::format("{}-{}-{}", text.substr(0, 4), text.substr(4, 2), text.substr(6, 2));
        rest = text.substr(CompactForm.size());
    }
    else
        return std::nullopt;

    if (!rest.empty() && rest.front() != ' ' && rest.front() != 'T')
        return std::nullopt;
    auto const time = rest.empty() ? std::optional { std::string { "00:00:00.000" } } : CompleteTime(rest.substr(1));
    if (!time)
        return std::nullopt;
    return isDate ? std::format("'{}'", date) : std::format("'{} {}'", date, *time);
}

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
    if (std::holds_alternative<Binary>(type) || std::holds_alternative<VarBinary>(type))
        if (auto const bytes = ParseBinaryLiteral(value))
            return target.BinaryDefaultLiteral(*bytes);
    if (target.StoresTemporalValuesAsText())
        if (auto literal = CanonicalTemporalLiteral(type, value))
            return *std::move(literal);
    return TranslateStringLiteral(target, value);
}

} // namespace Lightweight::detail
