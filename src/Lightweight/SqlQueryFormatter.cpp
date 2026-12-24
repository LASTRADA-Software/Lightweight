// SPDX-License-Identifier: Apache-2.0

#include "QueryFormatter/PostgreSqlFormatter.hpp"
#include "QueryFormatter/SQLiteFormatter.hpp"
#include "QueryFormatter/SqlServerFormatter.hpp"
#include "SqlAdvisoryLock.hpp"
#include "SqlBackup/Sha256.hpp"
#include "SqlConnection.hpp"
#include "SqlErrorDetection.hpp"
#include "SqlLogger.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlStatement.hpp"
#include "Utils.hpp"

#include <reflection-cpp/reflection.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <thread>

using namespace std::string_view_literals;

namespace Lightweight
{

namespace
{
    /// Appends @p name to @p out between @p open and @p close, doubling every @p close the name holds.
    /// @param out The string to append to.
    /// @param name The identifier.
    /// @param open The opening quote character.
    /// @param close The closing quote character.
    void AppendDelimited(std::string& out, std::string_view name, char open, char close)
    {
        out.push_back(open);
        while (true)
        {
            auto const position = name.find(close);
            if (position == std::string_view::npos)
                break;
            out.append(name.substr(0, position + 1));
            out.push_back(close);
            name.remove_prefix(position + 1);
        }
        out.append(name);
        out.push_back(close);
    }
} // namespace

void SqlQueryFormatter::AppendQuotedIdentifier(std::string& out, std::string_view name)
{
    AppendDelimited(out, name, '"', '"');
}

void SqlQueryFormatter::AppendBracketQuotedIdentifier(std::string& out, std::string_view name)
{
    AppendDelimited(out, name, '[', ']');
}

std::string SqlQueryFormatter::QuoteIdentifier(std::string_view name)
{
    std::string result;
    result.reserve(name.size() + 2);
    AppendQuotedIdentifier(result, name);
    return result;
}

std::string SqlQueryFormatter::IndexName(std::string_view schema, std::string_view table, std::string_view column)
{
    constexpr std::string_view Suffix = "_index";
    if (schema.empty())
        return ShortenName(std::format("{}_{}", table, column), MaxConstraintNameLength - Suffix.size()).append(Suffix);
    return ShortenName(std::format("{}_{}_{}", schema, table, column), MaxConstraintNameLength - Suffix.size())
        .append(Suffix);
}

std::string SqlQueryFormatter::ForeignKeyActionClauses(SqlForeignKeyAction onDelete,
                                                       SqlForeignKeyAction onUpdate,
                                                       bool supportsRestrict)
{
    auto const clause = [supportsRestrict](std::string_view event, SqlForeignKeyAction action) -> std::string {
        switch (action)
        {
            case SqlForeignKeyAction::NoAction:
                return {};
            case SqlForeignKeyAction::Restrict:
                return supportsRestrict ? std::format(" ON {} RESTRICT", event) : std::string {};
            case SqlForeignKeyAction::Cascade:
                return std::format(" ON {} CASCADE", event);
            case SqlForeignKeyAction::SetNull:
                return std::format(" ON {} SET NULL", event);
            case SqlForeignKeyAction::SetDefault:
                return std::format(" ON {} SET DEFAULT", event);
        }
        return {};
    };
    return clause("DELETE", onDelete) + clause("UPDATE", onUpdate);
}

std::string SqlQueryFormatter::ShortenConstraintName(std::string name)
{
    return ShortenName(std::move(name), MaxConstraintNameLength);
}

std::string SqlQueryFormatter::ShortenName(std::string name, std::size_t maxLength)
{
    if (name.size() <= maxLength)
        return name;
    constexpr std::size_t HashLength = 16;
    auto const hash = SqlBackup::Sha256::Hash(name).substr(0, HashLength);
    auto length = maxLength - HashLength - 1;
    // Do not cut a UTF-8 sequence in two.
    while (length > 0 && (static_cast<unsigned char>(name[length]) & 0xC0) == 0x80)
        --length;
    name.resize(length);
    name += '_';
    name += hash;
    return name;
}

std::string SqlQueryFormatter::QuoteBracketIdentifier(std::string_view name)
{
    std::string result;
    result.reserve(name.size() + 2);
    AppendBracketQuotedIdentifier(result, name);
    return result;
}

namespace
{
    /// The length of the quoted identifier that starts @p text - `"..."` with inner double quotes doubled, or
    /// `[...]` as @p brackets reads it - or 0 when none does or it is not closed.
    /// @param text The text.
    /// @param brackets How the dialect reads a bracketed name.
    /// @return The number of characters of the quoted identifier, its quotes included.
    [[nodiscard]] std::size_t QuotedIdentifierLength(std::string_view text, BracketIdentifiers brackets) noexcept
    {
        auto const bracketed = text.starts_with('[') && brackets != BracketIdentifiers::None;
        if (!text.starts_with('"') && !bracketed)
            return 0;
        auto const close = bracketed ? ']' : '"';
        auto const doubling = !bracketed || brackets == BracketIdentifiers::DoubledClosingBracket;
        // Up to the closing character that is not doubled (where doubling escapes it).
        auto position = std::size_t { 1 };
        while (position < text.size())
        {
            if (text[position] != close)
                ++position;
            else if (doubling && position + 1 < text.size() && text[position + 1] == close)
                position += 2;
            else
                return position + 1;
        }
        return 0;
    }

    /// Reads @p text as one or more quoted identifiers joined by dots (see QuotedIdentifierLength()), and
    /// nothing else.
    ///
    /// The chain comes back as written, except that on a dialect that ends `[...]` at the first `]` (SQLite)
    /// each bracketed part is written as the same name in double quotes: the database reads both alike, but
    /// the SQLite ODBC driver's own scan of the statement does not read `[...]` as quoted, and rewrote a
    /// `{...}` it found in a bracketed name.
    /// @param text The text.
    /// @param brackets How the dialect reads a bracketed name.
    /// @return The chain as it goes into a statement, or none when @p text is no such chain.
    [[nodiscard]] std::optional<std::string> QuotedIdentifierChain(std::string_view text, BracketIdentifiers brackets)
    {
        auto chain = std::string {};
        while (true)
        {
            auto const length = QuotedIdentifierLength(text, brackets);
            if (length == 0)
                return std::nullopt;
            auto const part = text.substr(0, length);
            if (part.starts_with('[') && brackets == BracketIdentifiers::UpToFirstClosingBracket)
                SqlQueryFormatter::AppendQuotedIdentifier(chain, part.substr(1, part.size() - 2));
            else
                chain += part;
            text.remove_prefix(length);
            if (text.empty())
                return chain;
            if (text.front() != '.' || text.size() == 1)
                return std::nullopt;
            chain += '.';
            text.remove_prefix(1);
        }
    }
} // namespace

namespace
{
    /// Reads a column default as the forms of a ColumnDefaultGrammar, by recursive descent.
    class ColumnDefaultParser
    {
      public:
        /// How deeply values may nest (parentheses, arguments, casts) before the text is refused.
        static constexpr std::size_t MaxDepth = 32;

        ColumnDefaultParser(std::string_view text, ColumnDefaultGrammar const& grammar) noexcept:
            _text { text },
            _grammar { grammar }
        {
        }

        /// @return Why the text is not one accepted value with nothing after it, or none.
        std::optional<std::string> Problem()
        {
            // Inside a literal too: a line break ends a comment the database may see where this grammar
            // does not, and a control character is no part of any value a catalog reports.
            if (auto const at = ControlCharacterAt())
            {
                _position = *at;
                return Describe("a line break or another control character is not part of a value");
            }
            auto const parsed = Value(0);
            if (parsed)
                SkipSpace();
            if (_commentAt)
            {
                _position = *_commentAt;
                return Describe("a comment is not part of a value");
            }
            if (!parsed)
                return _problem;
            if (!AtEnd())
                return Describe("more text follows the value");
            return std::nullopt;
        }

      private:
        std::string_view _text;
        ColumnDefaultGrammar const& _grammar;
        std::size_t _position = 0;
        std::string _problem;
        /// Where a comment starts between two tokens, if one does.
        std::optional<std::size_t> _commentAt;

        [[nodiscard]] std::string Describe(std::string_view what) const
        {
            return std::format("it is not a default restore accepts: {} at character {}", what, _position + 1);
        }

        bool Fail(std::string_view what)
        {
            _problem = Describe(what);
            return false;
        }

        [[nodiscard]] bool AtEnd() const noexcept
        {
            return _position >= _text.size();
        }

        [[nodiscard]] char Peek() const noexcept
        {
            return AtEnd() ? '\0' : _text[_position];
        }

        /// The first control character other than a tab, if any.
        [[nodiscard]] std::optional<std::size_t> ControlCharacterAt() const noexcept
        {
            for (auto const position: std::views::iota(std::size_t { 0 }, _text.size()))
                if (_text[position] != '\t' && detail::ControlCharacterLength(_text.substr(position)) > 0)
                    return position;
            return std::nullopt;
        }

        /// Moves past spaces and tabs, the only white space a value may hold. Every position it stops at lies
        /// between two tokens, outside any quoted text: where the database's lexer would start a comment
        /// there, it is noted, and the value refused.
        void SkipSpace() noexcept
        {
            while (Peek() == ' ' || Peek() == '\t')
                ++_position;
            auto const rest = _text.substr(std::min(_position, _text.size()));
            if (!_commentAt && (rest.starts_with("--") || rest.starts_with("/*")))
                _commentAt = _position;
        }

        /// Consumes @p c after optional white space.
        bool Accept(char c) noexcept
        {
            SkipSpace();
            if (Peek() != c)
                return false;
            ++_position;
            return true;
        }

        bool Expect(char c)
        {
            return Accept(c) || Fail(std::format("'{}' expected", c));
        }

        // ASCII only, whatever the locale: a byte above 0x7F outside quoted text belongs to no token here.
        [[nodiscard]] static bool IsLetter(char c) noexcept
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        }

        [[nodiscard]] static bool IsDigit(char c) noexcept
        {
            return c >= '0' && c <= '9';
        }

        [[nodiscard]] static bool IsHexDigit(char c) noexcept
        {
            return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        }

        [[nodiscard]] static bool IsWordStart(char c) noexcept
        {
            return IsLetter(c) || c == '_';
        }

        [[nodiscard]] static bool IsWordChar(char c) noexcept
        {
            return IsWordStart(c) || IsDigit(c);
        }

        [[nodiscard]] static char LowerAscii(char c) noexcept
        {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        }

        [[nodiscard]] static char UpperAscii(char c) noexcept
        {
            return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        }

        [[nodiscard]] static bool SameWord(std::string_view a, std::string_view b) noexcept
        {
            return std::ranges::equal(a, b, [](char x, char y) { return LowerAscii(x) == LowerAscii(y); });
        }

        [[nodiscard]] static bool Listed(std::span<std::string_view const> words, std::string_view word) noexcept
        {
            return std::ranges::any_of(words, [&](std::string_view listed) { return SameWord(listed, word); });
        }

        /// Reads a word after optional white space; empty when none starts here.
        std::string_view Word() noexcept
        {
            SkipSpace();
            auto const start = _position;
            if (IsWordStart(Peek()))
                while (IsWordChar(Peek()))
                    ++_position;
            return _text.substr(start, _position - start);
        }

        /// How quoted text reads a character that would otherwise end it.
        enum class Escaping : std::uint8_t
        {
            /// A doubled closing character stands for one.
            Doubling,
            /// Nothing escapes it: the first closing character ends the text (a SQLite `[name]`).
            None,
        };

        /// Whether quoted text may hold `{`, `}` and `?`.
        ///
        /// The ODBC drivers scan a statement themselves before the database reads it - for `?` parameter
        /// markers and `{...}` escape sequences - with a lexer of their own. All three track a plain `'...'`
        /// literal as the database does, so these characters are inert in one; in any other quoted text a
        /// driver may see them where the database does not (the SQLite driver does not read `[name]` as
        /// quoted, psqlODBC misreads some escape string literals), so they are not accepted there.
        enum class ScannerCharacters : std::uint8_t
        {
            /// Inert, as in a plain string literal.
            Allowed,
            /// Not accepted.
            Refused,
        };

        [[nodiscard]] static bool IsScannerCharacter(char c) noexcept
        {
            return c == '{' || c == '}' || c == '?';
        }

        /// Reads text up to @p close, escaped as @p escaping says, holding `{`, `}` and `?` only as
        /// @p scanner allows. The opening character is consumed already.
        bool QuotedText(char close, Escaping escaping, ScannerCharacters scanner)
        {
            while (!AtEnd())
            {
                auto const c = _text[_position++];
                if (scanner == ScannerCharacters::Refused && IsScannerCharacter(c))
                {
                    --_position;
                    return Fail("a brace or a parameter marker is not part of a value");
                }
                if (c == close)
                {
                    if (escaping == Escaping::None || Peek() != close)
                        return true;
                    ++_position;
                }
            }
            return Fail("unterminated quoted text");
        }

        /// Reads the digits of a hex or bit string literal and its closing quote; the opening one is consumed.
        bool DigitText()
        {
            while (IsHexDigit(Peek()))
                ++_position;
            if (Peek() != '\'')
                return Fail("a hex or bit string literal holds digits only");
            ++_position;
            return true;
        }

        bool Number()
        {
            if (_grammar.hexNumbers && Peek() == '0' && _position + 1 < _text.size()
                && (_text[_position + 1] == 'x' || _text[_position + 1] == 'X'))
            {
                _position += 2;
                while (IsHexDigit(Peek()))
                    ++_position;
                if (IsWordChar(Peek()))
                    return Fail("a number runs into a word");
                return true;
            }
            auto const digits = [this] {
                auto const start = _position;
                while (IsDigit(Peek()))
                    ++_position;
                return _position > start;
            };
            auto const integral = digits();
            auto fraction = false;
            if (Peek() == '.')
            {
                ++_position;
                fraction = digits();
            }
            if (!integral && !fraction)
                return Fail("a number expected");
            if (Peek() == 'e' || Peek() == 'E')
            {
                ++_position;
                if (Peek() == '+' || Peek() == '-')
                    ++_position;
                if (!digits())
                    return Fail("an exponent expected");
            }
            if (IsWordChar(Peek()))
                return Fail("a number runs into a word");
            return true;
        }

        /// A name part: a word, a "quoted" name or, where the dialect has them, a [bracketed] name.
        bool NamePart()
        {
            SkipSpace();
            if (Peek() == '"')
            {
                ++_position;
                return QuotedText('"', Escaping::Doubling, ScannerCharacters::Refused);
            }
            if (Peek() == '[' && _grammar.bracketNames != BracketIdentifiers::None)
            {
                ++_position;
                return QuotedText(']',
                                  _grammar.bracketNames == BracketIdentifiers::DoubledClosingBracket ? Escaping::Doubling
                                                                                                     : Escaping::None,
                                  ScannerCharacters::Refused);
            }
            return !Word().empty() || Fail("a name expected");
        }

        /// A name of parts joined by dots.
        bool QualifiedName()
        {
            if (!NamePart())
                return false;
            while (Accept('.'))
                if (!NamePart())
                    return false;
            return true;
        }

        /// A type name: a qualified name, the words that may continue it, an optional size and array brackets.
        bool TypeName()
        {
            if (!QualifiedName())
                return false;
            // Further words only from the list: an unlisted word ends the type name, and the value with it.
            auto mark = _position;
            while (Listed(_grammar.typeNameWords, Word()))
                mark = _position;
            _position = mark;
            if (Accept('('))
            {
                if (SameWord(Word(), "max"))
                    return Expect(')');
                SkipSpace();
                if (!Number())
                    return false;
                if (Accept(','))
                {
                    SkipSpace();
                    if (!Number())
                        return false;
                }
                if (!Expect(')'))
                    return false;
            }
            while (_grammar.arrayConstructors && Accept('['))
                if (!Expect(']'))
                    return false;
            return true;
        }

        /// Values separated by commas up to @p close, which is consumed.
        bool ValueList(char close, std::size_t depth)
        {
            if (Accept(close))
                return true;
            do
            {
                if (!Value(depth))
                    return false;
            } while (Accept(','));
            return Expect(close);
        }

        bool StringAfterPrefix(char prefix)
        {
            ++_position; // the quote
            if (prefix != '\0' && _grammar.digitStringPrefixes.contains(prefix))
                return DigitText();
            return QuotedText('\'', Escaping::Doubling, ScannerCharacters::Allowed);
        }

        /// The `(n)` of a keyword that takes a precision, after its opening parenthesis.
        bool Precision()
        {
            SkipSpace();
            auto const start = _position;
            while (IsDigit(Peek()))
                ++_position;
            if (_position == start)
                return Fail("a precision expected");
            return Expect(')');
        }

        /// `type, value[, style])` of CONVERT, after its opening parenthesis.
        bool ConvertArguments(std::size_t depth)
        {
            if (!TypeName() || !Expect(',') || !Value(depth + 1))
                return false;
            // The style, which the catalog reports as a value of its own, e.g. (0).
            if (Accept(',') && !Value(depth + 1))
                return false;
            return Expect(')');
        }

        /// `value AS type)` of CAST, after its opening parenthesis.
        bool CastArguments(std::size_t depth)
        {
            if (!Value(depth + 1))
                return false;
            if (!SameWord(Word(), "AS"))
                return Fail("AS expected");
            return TypeName() && Expect(')');
        }

        /// `VALUE FOR sequence` after the word NEXT.
        bool NextValueFor()
        {
            if (!SameWord(Word(), "VALUE") || !SameWord(Word(), "FOR"))
                return Fail("NEXT VALUE FOR expected");
            return QualifiedName();
        }

        /// A primary value that starts with a word: a prefixed string, a keyword, a call or a construct.
        bool WordValue(std::size_t depth)
        {
            auto const word = Word();
            if (word.size() == 1 && Peek() == '\'')
            {
                auto const prefix = UpperAscii(word.front());
                if (_grammar.stringPrefixes.contains(prefix))
                    return StringAfterPrefix(prefix);
                return Fail("a string prefix that is not accepted");
            }
            if (_grammar.arrayConstructors && SameWord(word, "ARRAY") && Accept('['))
                return ValueList(']', depth + 1);
            if (_grammar.convertFunction && SameWord(word, "CONVERT") && Accept('('))
                return ConvertArguments(depth);
            if (_grammar.castFunction && SameWord(word, "CAST") && Accept('('))
                return CastArguments(depth);
            if (_grammar.nextValueFor && SameWord(word, "NEXT"))
                return NextValueFor();
            if (Listed(_grammar.functions, word) && Accept('('))
                return ValueList(')', depth + 1);
            if (Listed(_grammar.keywords, word))
                return !Listed(_grammar.precisionKeywords, word) || !Accept('(') || Precision();
            return Fail(word.empty() ? std::string_view { "a value expected" } : "a name that is not accepted");
        }

        bool Primary(std::size_t depth)
        {
            SkipSpace();
            auto const c = Peek();
            if (c == '(')
            {
                ++_position;
                return Value(depth + 1) && Expect(')');
            }
            if (c == '\'')
                return StringAfterPrefix('\0');
            if (c == '"' && _grammar.doubleQuotedStrings)
            {
                ++_position;
                return QuotedText('"', Escaping::Doubling, ScannerCharacters::Refused);
            }
            if (IsDigit(c) || c == '.')
                return Number();
            if (IsWordStart(c))
                return WordValue(depth);
            return Fail("a value expected");
        }

        bool Value(std::size_t depth)
        {
            if (depth > MaxDepth)
                return Fail("values nested too deeply");
            if (Accept('-') || Accept('+'))
                return Value(depth + 1);
            if (!Primary(depth))
                return false;
            while (_grammar.typeCasts)
            {
                SkipSpace();
                if (!_text.substr(_position).starts_with("::"))
                    break;
                _position += 2;
                if (!TypeName())
                    return false;
            }
            return true;
        }
    };
} // namespace

std::optional<std::string> SqlQueryFormatter::ColumnDefaultProblemIn(std::string_view expression,
                                                                     ColumnDefaultGrammar const& grammar)
{
    return ColumnDefaultParser { expression, grammar }.Problem();
}

std::string SqlQueryFormatter::FormatTableReference(std::string_view table, BracketIdentifiers brackets)
{
    if (auto chain = QuotedIdentifierChain(table, brackets))
        return std::move(*chain);
    return QuoteIdentifier(table);
}

std::string SqlQueryFormatter::FormatTableName(std::string_view schema, std::string_view table)
{
    if (schema.empty())
        return QuoteIdentifier(table);
    return std::format("{}.{}", QuoteIdentifier(schema), QuoteIdentifier(table));
}

std::optional<std::size_t> SqlQueryFormatter::CountSelectedColumns(std::string_view fields) noexcept
{
    auto count = std::size_t { 1 };
    auto depth = std::size_t { 0 };
    auto last = char { ',' };
    auto position = std::size_t { 0 };
    while (position < fields.size())
    {
        auto const c = fields[position];
        if (c == '"' || c == '\'' || c == '[')
        {
            auto const close = fields.find(c == '[' ? ']' : c, position + 1);
            if (close == std::string_view::npos)
                return std::nullopt;
            // A doubled quote ends one quoted text and starts the next.
            position = close + 1;
            last = c;
            continue;
        }
        if (c == '(')
            ++depth;
        else if (c == ')' && depth > 0)
            --depth;
        else if (c == ',' && depth == 0)
            ++count;
        else if (c == '*' && depth == 0 && (last == ',' || last == '.'))
            return std::nullopt;
        if (c != ' ')
            last = c;
        ++position;
    }
    return count;
}

std::string SqlQueryFormatter::SelectCountDistinct(std::string_view fields,
                                                   std::string_view fromTable,
                                                   std::string_view fromTableAlias,
                                                   std::string_view tableJoins,
                                                   std::string_view whereCondition) const
{
    return std::format(R"(SELECT COUNT(*) FROM ({}) AS "distinct_rows")",
                       SelectAll(true, fields, fromTable, fromTableAlias, tableJoins, whereCondition, {}, {}));
}

std::string SqlQueryFormatter::TemporalLiteral(SqlDate const& value) const
{
    return std::format("'{}'", value);
}

std::string SqlQueryFormatter::TemporalLiteral(SqlTime const& value) const
{
    return std::format("'{}'", value);
}

std::string SqlQueryFormatter::TemporalLiteral(SqlDateTime const& value) const
{
    return std::format("'{}'", value);
}

std::string SqlQueryFormatter::DoubleQuoteCharacter(std::string_view text, char quote)
{
    std::string result;
    result.reserve(text.size());
    for (char const character: text)
    {
        result.push_back(character);
        if (character == quote)
            result.push_back(quote);
    }
    return result;
}

SqlQueryFormatter const& SqlQueryFormatter::Sqlite()
{
    static SQLiteQueryFormatter const formatter {};
    return formatter;
}

SqlQueryFormatter const& SqlQueryFormatter::SqlServer()
{
    static SqlServerQueryFormatter const formatter {};
    return formatter;
}

SqlQueryFormatter const& SqlQueryFormatter::PostgrSQL()
{
    static PostgreSqlFormatter const formatter {};
    return formatter;
}

bool detail::ConvertsNarrowIntegerCTypes(SqlServerType serverType) noexcept
{
    auto const* formatter = SqlQueryFormatter::Get(serverType);
    return formatter == nullptr || formatter->ConvertsNarrowIntegerCTypes();
}

bool detail::BooleanTrueMayBeMinusOne(SqlServerType serverType) noexcept
{
    auto const* formatter = SqlQueryFormatter::Get(serverType);
    return formatter != nullptr && formatter->BooleanTrueMayBeMinusOne();
}

bool detail::ReportsUnconvertibleCellsAsNull(SqlServerType serverType) noexcept
{
    auto const* formatter = SqlQueryFormatter::Get(serverType);
    return formatter != nullptr && formatter->ReportsUnconvertibleCellsAsNull();
}

SqlQueryFormatter const* SqlQueryFormatter::Get(SqlServerType serverType) noexcept
{
    static std::array<SqlQueryFormatter const*, 5> const formatters = {
        nullptr, &SqlQueryFormatter::SqlServer(), &SqlQueryFormatter::PostgrSQL(), &SqlQueryFormatter::Sqlite(),
        nullptr, // MySQL
    };
    return formatters[static_cast<size_t>(serverType)];
}

namespace
{

    /// Puts a setting of the database session back when a scope ends, however it ends.
    class SessionSettingRestorer
    {
      public:
        /// @param connection The connection whose session was changed.
        /// @param restoreStatement The statement that sets the previous value again.
        SessionSettingRestorer(SqlConnection& connection, std::string restoreStatement) noexcept:
            _connection { connection },
            _restoreStatement { std::move(restoreStatement) }
        {
        }

        SessionSettingRestorer(SessionSettingRestorer const&) = delete;
        SessionSettingRestorer& operator=(SessionSettingRestorer const&) = delete;
        SessionSettingRestorer(SessionSettingRestorer&&) = delete;
        SessionSettingRestorer& operator=(SessionSettingRestorer&&) = delete;

        ~SessionSettingRestorer()
        {
            try
            {
                auto stmt = SqlStatement { _connection };
                [[maybe_unused]] auto const cursor = stmt.ExecuteDirect(_restoreStatement);
            }
            catch (std::exception const& error)
            {
                // PostgreSQL refuses it in a transaction that has failed; its rollback restores the setting.
                detail::ReportToLogger([&](SqlLogger& logger) {
                    logger.OnWarning(
                        std::format("Restoring a session setting with '{}' failed: {}", _restoreStatement, error.what()));
                });
            }
        }

      private:
        SqlConnection& _connection;
        std::string _restoreStatement;
    };

    /// Internal table name for SQLite's lock-table implementation. Exposed
    /// to tooling (e.g. `dbtool hard-reset`) via
    /// `SqlAdvisoryLockHandler::BookkeepingTableNames()` so the table is
    /// recognised as infrastructure rather than mistaken for user data.
    constexpr std::string_view kSqliteLockTableName = "_lightweight_locks";

    /// SQLite advisory-lock implementation: maintain a `_lightweight_locks`
    /// table whose `lock_name` column has a UNIQUE / PRIMARY KEY constraint.
    /// Acquiring is an `INSERT` that does nothing when the name is there already;
    /// it is repeated until it inserts the row or the timeout is over. `PRAGMA
    /// busy_timeout` bounds the wait for the database file itself, and is put back
    /// to what it was afterwards.
    ///
    /// The lock is a row, so unlike the locks of the other databases it stays when
    /// the holding process dies. The failure message names the row to delete then.
    class SqliteAdvisoryLockHandler final: public SqlAdvisoryLockHandler
    {
      public:
        [[nodiscard]] std::expected<void, SqlLockError> TryAcquire(SqlConnection& connection,
                                                                   std::string_view lockName,
                                                                   std::chrono::milliseconds timeout) const override
        {
            using Clock = std::chrono::steady_clock;
            constexpr auto MaxRetryDelay = std::chrono::milliseconds { 50 };

            auto const startedAt = Clock::now();
            auto const remainingTime = [&] {
                auto const elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - startedAt);
                return (std::max) (std::chrono::milliseconds { 0 }, timeout - elapsed);
            };

            auto lastError = std::optional<SqlErrorInfo> {};
            auto const failure = [&](SqlLockFailureReason reason, std::string message) {
                return std::unexpected(SqlLockError {
                    .reason = reason,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message = std::move(message),
                    .info = lastError,
                });
            };

            // The row would go with the transaction's rollback, and another connection could take the lock while this
            // one still believes to hold it.
            if (connection.TransactionActive())
                return failure(SqlLockFailureReason::ParameterError,
                               std::format("SqlScopedLock: the lock '{}' cannot be taken inside a transaction: on SQLite it "
                                           "is a row, which a rollback would remove. Take the lock before the transaction",
                                           lockName));

            try
            {
                auto stmt = SqlStatement { connection };
                auto const previousTimeout = stmt.ExecuteDirectScalar<int64_t>("PRAGMA busy_timeout;").value_or(0);
                auto const restorer =
                    SessionSettingRestorer { connection, std::format("PRAGMA busy_timeout = {};", previousTimeout) };

                for (auto delay = std::chrono::milliseconds { 1 };; delay = (std::min) (delay * 2, MaxRetryDelay))
                {
                    auto const inserted = TryInsertLockRow(stmt, lockName, remainingTime());
                    if (inserted.value_or(false))
                        return {};
                    if (!inserted)
                    {
                        lastError = inserted.error();
                        if (!IsTransientError(*lastError))
                            return failure(SqlLockFailureReason::DriverError,
                                           std::format("SqlScopedLock: SQLite acquire of '{}' failed: {}",
                                                       lockName,
                                                       lastError->message));
                    }
                    else
                        lastError.reset();

                    if (remainingTime() == std::chrono::milliseconds { 0 })
                        break;
                    std::this_thread::sleep_for((std::min) (delay, remainingTime()));
                }
            }
            catch (SqlException const& ex)
            {
                lastError = ex.info();
                return failure(SqlLockFailureReason::DriverError,
                               std::format("SqlScopedLock: SQLite acquire of '{}' failed: {}", lockName, ex.info().message));
            }

            return failure(SqlLockFailureReason::Timeout,
                           std::format("SqlScopedLock: SQLite database is locked, could not acquire lock '{}' within {} ms. "
                                       "If the process that held it has died, delete its row from the table {}",
                                       lockName,
                                       timeout.count(),
                                       kSqliteLockTableName));
        }

      private:
        /// Tries once to insert the row of the lock, creating the table when needed.
        ///
        /// @param stmt The statement to use.
        /// @param lockName The name of the lock.
        /// @param busyTimeout How long to wait for another connection's write to the database file.
        /// @return Whether the row was inserted, false if another holder's row is there; or the error.
        [[nodiscard]] static std::expected<bool, SqlErrorInfo> TryInsertLockRow(SqlStatement& stmt,
                                                                                std::string_view lockName,
                                                                                std::chrono::milliseconds busyTimeout)
        {
            // SQLite keeps the timeout in an int.
            constexpr auto MaxBusyTimeout = int64_t { (std::numeric_limits<int>::max)() };
            try
            {
                {
                    [[maybe_unused]] auto const cursor = stmt.ExecuteDirect(std::format(
                        "PRAGMA busy_timeout = {};", (std::min) (int64_t { busyTimeout.count() }, MaxBusyTimeout)));
                }
                {
                    [[maybe_unused]] auto const cursor =
                        stmt.ExecuteDirect(std::format(R"(CREATE TABLE IF NOT EXISTS "{}" ()"
                                                       R"("lock_name" VARCHAR(255) PRIMARY KEY, )"
                                                       R"("acquired_at" TEXT DEFAULT CURRENT_TIMESTAMP);)",
                                                       kSqliteLockTableName));
                }
                auto cursor = stmt.ExecuteDirect(std::format(R"(INSERT OR IGNORE INTO "{}" ("lock_name") VALUES ({});)",
                                                             kSqliteLockTableName,
                                                             SqlQueryFormatter::Sqlite().StringLiteral(lockName)));
                return cursor.NumRowsAffected() > 0;
            }
            catch (SqlException const& ex)
            {
                return std::unexpected { ex.info() };
            }
        }

      public:
        [[nodiscard]] std::expected<void, SqlLockError> Release(SqlConnection& connection,
                                                                std::string_view lockName) const override
        {
            try
            {
                auto stmt = SqlStatement { connection };
                [[maybe_unused]] auto deleteCursor =
                    stmt.ExecuteDirect(std::format(R"(DELETE FROM "{}" WHERE "lock_name" = {};)",
                                                   kSqliteLockTableName,
                                                   SqlQueryFormatter::Sqlite().StringLiteral(lockName)));
                return {};
            }
            catch (SqlException const& ex)
            {
                // Idempotent-Release contract: "lock that's already gone" is success.
                // After `dbtool hard-reset` drops `_lightweight_locks`, the holder
                // process's destructor still tries to release. The table is gone,
                // which means the lock is gone too — exactly the case the contract
                // says must be a no-op.
                if (ex.info().message.contains("no such table"))
                    return {};
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = {},
                    .message = std::format("SqlScopedLock: SQLite release of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }

        [[nodiscard]] std::vector<std::string_view> BookkeepingTableNames() const noexcept override
        {
            return { kSqliteLockTableName };
        }
    };

    /// SQL Server advisory-lock implementation: `sp_getapplock` /
    /// `sp_releaseapplock` with `@LockOwner=N'Session'`. The acquire stored
    /// procedure returns a result code:
    ///   0   granted synchronously
    ///   1   granted after waiting
    ///  -1   timeout
    ///  -2   request cancelled
    ///  -3   deadlock victim
    /// -999  parameter validation / call error
    /// We map each negative code to a distinct `SqlLockFailureReason` so
    /// callers can decide whether to retry, escalate, or surface to a human.
    class SqlServerAdvisoryLockHandler final: public SqlAdvisoryLockHandler
    {
        /// Declares @c \@resource, the name the lock has on the server. That takes 255 characters and cuts off the
        /// rest, so of a longer name the end is replaced by the hash of all of it: names that begin alike stay two
        /// locks.
        /// @param lockName The name of the lock.
        /// @return The statement.
        [[nodiscard]] static std::string DeclareResource(std::string_view lockName)
        {
            return std::format("DECLARE @name NVARCHAR(MAX) = {}; "
                               "DECLARE @resource NVARCHAR(255) = CASE WHEN DATALENGTH(@name) <= 510 THEN @name "
                               "ELSE LEFT(@name, 191) + CONVERT(NVARCHAR(64), HASHBYTES('SHA2_256', @name), 2) END; ",
                               SqlQueryFormatter::SqlServer().StringLiteral(lockName));
        }

      public:
        [[nodiscard]] std::expected<void, SqlLockError> TryAcquire(SqlConnection& connection,
                                                                   std::string_view lockName,
                                                                   std::chrono::milliseconds timeout) const override
        {
            // SET NOCOUNT ON suppresses the per-statement row-count "DONE"
            // tokens that would otherwise surface as additional result sets
            // on top of the SELECT @result we actually consume. Combined with
            // SqlStatement::CloseCursor draining via SQLMoreResults, this
            // guarantees no pending token survives the lock acquire. The
            // session's own NOCOUNT setting is restored before the batch ends,
            // since a SET in an ad-hoc batch would otherwise outlive it.
            auto const sql = std::format("DECLARE @nocount INT = @@OPTIONS & 512; "
                                         "SET NOCOUNT ON; "
                                         "DECLARE @result INT; "
                                         "{}"
                                         "EXEC @result = sp_getapplock @Resource = @resource, @LockMode = N'Exclusive', "
                                         "@LockTimeout = {}, @LockOwner = N'Session'; "
                                         "IF @nocount = 0 SET NOCOUNT OFF; "
                                         "SELECT @result;",
                                         DeclareResource(lockName),
                                         timeout.count());

            try
            {
                auto stmt = SqlStatement { connection };
                auto cursor = stmt.ExecuteDirect(sql);

                if (!cursor.FetchRow())
                    return std::unexpected(SqlLockError {
                        .reason = SqlLockFailureReason::DriverError,
                        .lockName = std::string { lockName },
                        .timeout = timeout,
                        .message = std::format("SqlScopedLock: sp_getapplock returned no result row for '{}'", lockName),
                        .info = std::nullopt,
                    });

                auto const result = cursor.GetColumn<int>(1);
                if (result >= 0)
                    return {};

                auto const reason = [&]() -> SqlLockFailureReason {
                    switch (result)
                    {
                        case -1:
                            return SqlLockFailureReason::Timeout;
                        case -2:
                            return SqlLockFailureReason::Cancelled;
                        case -3:
                            return SqlLockFailureReason::Deadlock;
                        case -999:
                            return SqlLockFailureReason::ParameterError;
                        default:
                            return SqlLockFailureReason::DriverError;
                    }
                }();
                auto const reasonText = [&]() -> std::string_view {
                    switch (reason)
                    {
                        case SqlLockFailureReason::Timeout:
                            return "timeout";
                        case SqlLockFailureReason::Cancelled:
                            return "cancelled";
                        case SqlLockFailureReason::Deadlock:
                            return "deadlock victim";
                        case SqlLockFailureReason::ParameterError:
                            return "parameter error";
                        default:
                            return "driver error";
                    }
                }();
                return std::unexpected(SqlLockError {
                    .reason = reason,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message =
                        std::format("SqlScopedLock: sp_getapplock '{}' failed ({}, code {})", lockName, reasonText, result),
                    .info = std::nullopt,
                });
            }
            catch (SqlException const& ex)
            {
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message =
                        std::format("SqlScopedLock: SQL Server acquire of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }

        [[nodiscard]] std::expected<void, SqlLockError> Release(SqlConnection& connection,
                                                                std::string_view lockName) const override
        {
            try
            {
                auto stmt = SqlStatement { connection };
                // SET NOCOUNT ON, restored afterwards — see TryAcquire above.
                // sp_releaseapplock's return-status result set is never fetched
                // here; relying on CloseCursor's SQLMoreResults drain to keep
                // the connection clean.
                [[maybe_unused]] auto releaseCursor =
                    stmt.ExecuteDirect(std::format("DECLARE @nocount INT = @@OPTIONS & 512; SET NOCOUNT ON; "
                                                   "{}"
                                                   "EXEC sp_releaseapplock @Resource = @resource, @LockOwner = N'Session'; "
                                                   "IF @nocount = 0 SET NOCOUNT OFF;",
                                                   DeclareResource(lockName)));
                return {};
            }
            catch (SqlException const& ex)
            {
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = {},
                    .message =
                        std::format("SqlScopedLock: SQL Server release of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }
    };

    /// PostgreSQL advisory-lock implementation: `pg_advisory_lock` keyed by
    /// the 64-bit hash of the lock name, preceded by `SET lock_timeout` so a
    /// contended lock fails instead of blocking forever. The timeout signal
    /// is SQLSTATE `55P03` (`lock_not_available`); anything else surfaces as
    /// `DriverError`.
    class PostgreSqlAdvisoryLockHandler final: public SqlAdvisoryLockHandler
    {
      public:
        [[nodiscard]] std::expected<void, SqlLockError> TryAcquire(SqlConnection& connection,
                                                                   std::string_view lockName,
                                                                   std::chrono::milliseconds timeout) const override
        {
            auto stmt = SqlStatement { connection };

            // A lock_timeout of 0 means no limit, so "do not wait" needs the function that does not.
            if (timeout <= std::chrono::milliseconds { 0 })
                return TryAcquireWithoutWaiting(stmt, lockName);

            // SET lock_timeout: bound the wait. A separate try/catch so a setup failure
            // surfaces as DriverError and not Timeout.
            auto restorer = std::optional<SessionSettingRestorer> {};
            try
            {
                auto const previousTimeout = stmt.ExecuteDirectScalar<std::string>("SHOW lock_timeout;").value_or("0");
                restorer.emplace(connection, std::format("SET lock_timeout = '{}';", previousTimeout));
                [[maybe_unused]] auto timeoutCursor =
                    stmt.ExecuteDirect(std::format("SET lock_timeout = '{} ms';", timeout.count()));
            }
            catch (SqlException const& ex)
            {
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message = std::format("SqlScopedLock: PostgreSQL SET lock_timeout failed: {}", ex.info().message),
                    .info = ex.info(),
                });
            }

            try
            {
                [[maybe_unused]] auto lockCursor =
                    stmt.ExecuteDirect(std::format("SELECT pg_advisory_lock(hashtext({})::bigint);",
                                                   SqlQueryFormatter::PostgrSQL().StringLiteral(lockName)));
                return {};
            }
            catch (SqlException const& ex)
            {
                // Postgres signals a `lock_timeout` expiry with SQLSTATE 55P03
                // ("lock_not_available"). Anything else (driver disconnected, syntax
                // error, etc.) is a real driver error.
                auto const reason =
                    (ex.info().sqlState == "55P03") ? SqlLockFailureReason::Timeout : SqlLockFailureReason::DriverError;
                return std::unexpected(SqlLockError {
                    .reason = reason,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message =
                        (reason == SqlLockFailureReason::Timeout)
                            ? std::format(
                                  "SqlScopedLock: PostgreSQL lock '{}' timed out after {} ms", lockName, timeout.count())
                            : std::format(
                                  "SqlScopedLock: PostgreSQL acquire of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }

      private:
        /// Takes the lock if it is free.
        ///
        /// @param stmt The statement to use.
        /// @param lockName The name of the lock.
        /// @return Nothing, or why the lock was not taken: Timeout when another session holds it.
        [[nodiscard]] static std::expected<void, SqlLockError> TryAcquireWithoutWaiting(SqlStatement& stmt,
                                                                                        std::string_view lockName)
        {
            try
            {
                auto const acquired =
                    stmt.ExecuteDirectScalar<int64_t>(std::format("SELECT pg_try_advisory_lock(hashtext({})::bigint)::int;",
                                                                  SqlQueryFormatter::PostgrSQL().StringLiteral(lockName)));
                if (acquired.value_or(0) != 0)
                    return {};
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::Timeout,
                    .lockName = std::string { lockName },
                    .timeout = {},
                    .message = std::format("SqlScopedLock: PostgreSQL lock '{}' is held by another session", lockName),
                    .info = std::nullopt,
                });
            }
            catch (SqlException const& ex)
            {
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = {},
                    .message =
                        std::format("SqlScopedLock: PostgreSQL acquire of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }

      public:
        [[nodiscard]] std::expected<void, SqlLockError> Release(SqlConnection& connection,
                                                                std::string_view lockName) const override
        {
            try
            {
                auto stmt = SqlStatement { connection };
                [[maybe_unused]] auto unlockCursor =
                    stmt.ExecuteDirect(std::format("SELECT pg_advisory_unlock(hashtext({})::bigint);",
                                                   SqlQueryFormatter::PostgrSQL().StringLiteral(lockName)));
                return {};
            }
            catch (SqlException const& ex)
            {
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = {},
                    .message =
                        std::format("SqlScopedLock: PostgreSQL release of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }
    };

} // namespace

SqlAdvisoryLockHandler const& SqliteAdvisoryLockOps()
{
    static SqliteAdvisoryLockHandler const handler {};
    return handler;
}

SqlAdvisoryLockHandler const& SqlServerAdvisoryLockOps()
{
    static SqlServerAdvisoryLockHandler const handler {};
    return handler;
}

SqlAdvisoryLockHandler const& PostgreSqlAdvisoryLockOps()
{
    static PostgreSqlAdvisoryLockHandler const handler {};
    return handler;
}

} // namespace Lightweight
