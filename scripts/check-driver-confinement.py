#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify that each database driver's API stays confined to that driver.

Lightweight reaches its database drivers through a compile-time seam
(`Driver::Visit`, `SqlStatement::VisitDriver`). Every ODBC type, constant, call
and header belongs in `src/Lightweight/Driver/Odbc/` or in a leaf data binder's
ODBC overload, and every SQLite identifier in `src/Lightweight/Driver/Sqlite3/`,
so that a build can contain any one driver as its only one.

Outside comments and string/character literals (raw string literals included),
each of the following is a violation of the ODBC driver's rules:

  * an include of <sql.h>, <sqlext.h>, <sqltypes.h>, <sqlucode.h> or <sqlspi.h>;
  * an ODBC typedef: SQLHSTMT, SQLHDBC, SQLHENV, SQLHANDLE, SQLHDESC, SQLRETURN,
    SQL[U]LEN, SQL[U]SMALLINT, SQL[U]INTEGER, SQL[U]BIGINT, SQLPOINTER,
    SQL[W]CHAR, SQLGUID;
  * an ODBC constant or macro: SQL_[A-Z0-9_]+;
  * an ODBC call: SQL[A-Z][a-z][A-Za-z]*( .

and each of the following of the SQLite3 driver's rules:

  * an include of <sqlite3.h> or <sqlite3ext.h>;
  * a SQLite function or type: sqlite3_[a-z0-9_]+, and the bare type sqlite3;
  * a SQLite constant or macro: SQLITE_[A-Z0-9_]+.

An allowlist entry is a path prefix relative to --root, optionally preceded by
the driver whose rules it lifts (`sqlite3: Driver/Sqlite3/`; no prefix means
`odbc:`). A file is exempt from exactly the drivers its entries name.

In addition, ODBC identifiers inside a preprocessor group whose condition names
LIGHTWEIGHT_DRIVER_SQLITE3 (not negated) are violations in every file,
ODBC-allowlisted ones included, unless they sit in a nested group whose
condition names LIGHTWEIGHT_DRIVER_ODBC: code compiled only for the SQLite
driver must not depend on ODBC. Each violation is printed as
`path:line: identifier`.

The ODBC region rule makes a build without ODBC possible. Outside the files an
`odbc-only:` allowlist entry names (CMake compiles those only with ODBC), each of

  * an ODBC API name (every identifier of the ODBC rules above),
  * an `Odbc::` qualified identifier, and
  * an include of a header under a `Odbc/` directory

must lie in a preprocessor group that is compiled only when LIGHTWEIGHT_DRIVER_ODBC
is defined. A condition is decided by its structure: `defined(M)`, `defined M`, `M`,
`&&` where any operand is decided, `||` where every operand is decided, `!` of a
condition that is decided when false, parentheses. The `#else` and `#elif` of a
group are decided by negating the conditions before them, so the `#else` of
`#if !defined(LIGHTWEIGHT_DRIVER_ODBC)` is a region and that of
`#if defined(LIGHTWEIGHT_DRIVER_ODBC)` is not. Anything else (comparisons,
function-like macros, an `||` with an undecided operand) is not decided, and code
under it counts as outside a region. A preprocessor directive is read as one
logical line, continued by a backslash or by a block comment that ends on a
later line, and the names on a conditional directive's own line are judged by
the groups around it (an `#if` by the groups it opens in, an `#elif` by the
groups around its own group). The rule's violations are errors;
--warn-odbc-regions turns them back into a summary that leaves the exit status
alone.

Usage:
    check-driver-confinement.py [--root DIR] [--allowlist FILE] [--warn-odbc-regions]
    check-driver-confinement.py --report-odbc-regions [--root DIR] [--allowlist FILE]
    check-driver-confinement.py --self-test

--report-odbc-regions prints every violation of the region rule as
`path:line: identifier`, then the count per file, and exits 0.

Exit status: 0 clean, 1 violations found, 2 usage error.
"""

from __future__ import annotations

import argparse
import bisect
import re
import subprocess
import sys
import tempfile
from collections.abc import Iterator
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

DEFAULT_ROOT = "src/Lightweight"
DEFAULT_ALLOWLIST = "scripts/driver-confinement-allowlist.txt"
SOURCE_SUFFIXES = {".h", ".hpp", ".c", ".cpp", ".cppm", ".ipp", ".inl"}

ODBC = "odbc"
SQLITE3 = "sqlite3"
KNOWN_DRIVERS = (ODBC, SQLITE3)
# An allowlist kind that is not a driver: files CMake compiles only with ODBC. They are exempt from the ODBC
# rules (they are ODBC code) and from the region rule.
ODBC_ONLY = "odbc-only"
ALLOWLIST_KINDS = (*KNOWN_DRIVERS, ODBC_ONLY)

# (rule name, pattern) per driver. Each pattern's group "id" is what gets reported.
ODBC_RULES: list[tuple[str, re.Pattern[str]]] = [
    (
        "include",
        re.compile(
            r"^[ \t]*#[ \t]*include[ \t]*[<\"](?P<id>(?:sql|sqlext|sqltypes|sqlucode|sqlspi)\.h)[>\"]",
            re.MULTILINE,
        ),
    ),
    (
        "type",
        re.compile(
            r"(?<![A-Za-z0-9_])(?P<id>SQL(?:H(?:STMT|DBC|ENV|ANDLE|DESC|WND)|RETURN|U?LEN|U?SMALLINT"
            r"|U?INTEGER|U?BIGINT|POINTER|[STUW]?CHAR|REAL|DOUBLE|FLOAT|GUID))(?![A-Za-z0-9_])"
        ),
    ),
    (
        "constant",
        re.compile(r"(?<![A-Za-z0-9_])(?P<id>SQL_[A-Z0-9_]+)(?![A-Za-z0-9_])"),
    ),
    (
        "call",
        re.compile(r"(?<![A-Za-z0-9_])(?P<id>SQL[A-Z][a-z][A-Za-z]*)\s*\("),
    ),
]

SQLITE3_RULES: list[tuple[str, re.Pattern[str]]] = [
    (
        "include",
        re.compile(r"^[ \t]*#[ \t]*include[ \t]*[<\"](?P<id>sqlite3(?:ext)?\.h)[>\"]", re.MULTILINE),
    ),
    (
        "identifier",
        re.compile(r"(?<![A-Za-z0-9_])(?P<id>sqlite3(?:_[a-z0-9_]+)?)(?![A-Za-z0-9_])"),
    ),
    (
        "constant",
        re.compile(r"(?<![A-Za-z0-9_])(?P<id>SQLITE_[A-Z0-9_]+)(?![A-Za-z0-9_])"),
    ),
]

RULES_BY_DRIVER: dict[str, list[tuple[str, re.Pattern[str]]]] = {ODBC: ODBC_RULES, SQLITE3: SQLITE3_RULES}

# What the region rule asks to sit inside an ODBC region: every ODBC rule, and the two spellings of reaching
# into the ODBC driver without naming an ODBC API (an `Odbc::` qualified name, an include below an `Odbc/` directory).
REGION_RULES: list[tuple[str, re.Pattern[str]]] = [
    *ODBC_RULES,
    ("qualified", re.compile(r"(?<![A-Za-z0-9_])(?P<id>Odbc::[A-Za-z_][A-Za-z0-9_]*)")),
    (
        "odbc-include",
        re.compile(r'^[ \t]*#[ \t]*include[ \t]*[<"](?P<id>(?:[^">]*/)?Odbc/[^">]*)[>"]', re.MULTILINE),
    ),
]

# A preprocessor conditional directive: its keyword and the rest of the line.
_CONDITIONAL = re.compile(
    r"^[ \t]*#[ \t]*(?P<keyword>if|ifdef|ifndef|elifdef|elifndef|elif|else|endif)\b(?P<condition>.*)$"
)
# The macro naming each driver in a preprocessor condition.
_DRIVER_MACROS = {ODBC: "LIGHTWEIGHT_DRIVER_ODBC", SQLITE3: "LIGHTWEIGHT_DRIVER_SQLITE3"}

_IDENT_CHAR = re.compile(r"[A-Za-z0-9_]")
_IDENTIFIER = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
# A preprocessing number as a whole, so a quote inside it (1'000, 0xFF'FF, 0b1010'1010) is a digit separator.
_PP_NUMBER = re.compile(r"\.?[0-9](?:[eEpP][+-]|[0-9A-Za-z_.]|'[0-9A-Za-z_])*")
_RAW_PREFIX = re.compile(r"(?:u8|u|U|L)?R")


def strip_comments_and_literals(text: str) -> str:
    """Blank out comments and string/char literals, keeping newlines and offsets.

    The contents of `#include "..."` are kept so the include rule still sees them.
    """
    return _strip(text)[0]


def _strip(text: str) -> tuple[str, list[tuple[int, int]]]:
    """strip_comments_and_literals(), plus the (start, end) offsets of every block comment."""
    out = list(text)
    block_comments: list[tuple[int, int]] = []
    i, n = 0, len(text)

    def blank(start: int, end: int) -> None:
        for k in range(start, end):
            if out[k] != "\n":
                out[k] = " "

    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            end = text.find("\n", i)
            end = n if end < 0 else end
            blank(i, end)
            i = end
        elif c == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            blank(i, end)
            block_comments.append((i, end))
            i = end
        elif c == '"':
            # Identifier-like characters directly before the quote form its prefix.
            start = i
            while start > 0 and _IDENT_CHAR.match(text[start - 1]):
                start -= 1
            prefix = text[start:i]
            if _RAW_PREFIX.fullmatch(prefix):
                open_paren = text.find("(", i + 1)
                delim = text[i + 1 : open_paren] if open_paren >= 0 else ""
                close = text.find(")" + delim + '"', open_paren + 1) if open_paren >= 0 else -1
                end = n if close < 0 else close + len(delim) + 2
                blank(i + 1, end - 1 if close >= 0 else end)
                i = end
                continue
            line_start = text.rfind("\n", 0, i) + 1
            # The prefix as stripped so far: a comment before the `#` (`/* x */ #include "..."`) is blank there.
            if re.match(r"[ \t]*#[ \t]*include[ \t]*$", "".join(out[line_start:i])):
                end = text.find('"', i + 1)
                i = n if end < 0 else end + 1
                continue
            k = i + 1
            while k < n and text[k] != '"' and text[k] != "\n":
                k += 2 if text[k] == "\\" else 1
            blank(i + 1, min(k, n))
            i = k + 1
        elif (number := _PP_NUMBER.match(text, i)) and (i == 0 or not _IDENT_CHAR.match(text[i - 1])):
            # Skipped whole: a quote inside a number is a digit separator, not a char literal.
            i = number.end()
        elif identifier := _IDENTIFIER.match(text, i):
            # Skipped whole, so digits inside an identifier never start a number.
            i = identifier.end()
        elif c == "'":
            k = i + 1
            while k < n and text[k] != "'" and text[k] != "\n":
                k += 2 if text[k] == "\\" else 1
            blank(i + 1, min(k, n))
            i = k + 1
        else:
            i += 1
    return "".join(out), block_comments


# A line that starts a preprocessor directive (after comments are blanked).
_DIRECTIVE = re.compile(r"^[ \t]*#")


def logical_lines(text: str) -> tuple[str, list[str | None]]:
    """Strip @p text (see strip_comments_and_literals) and split it into lines, a directive as one logical line.

    A directive continues on the next line after a backslash, and up to the line where a block comment it holds
    ends; its first line then holds the whole directive, and each line it continues on is None.
    @return The stripped text and its lines (index 0 = line 1).
    """
    code, block_comments = _strip(text)
    physical = code.split("\n")
    line_starts = [0]
    for line in physical[:-1]:
        line_starts.append(line_starts[-1] + len(line) + 1)

    def line_of(offset: int) -> int:
        return bisect.bisect_right(line_starts, offset) - 1

    # The last line of each block comment that starts on one line and ends on a later one.
    comment_ends: dict[int, int] = {}
    for start, end in block_comments:
        first, last = line_of(start), line_of(max(start, end - 1))
        if last > first:
            comment_ends[first] = max(comment_ends.get(first, first), last)

    lines: list[str | None] = list(physical)
    index = 0
    while index < len(physical):
        if not _DIRECTIVE.match(physical[index]):
            index += 1
            continue
        last = index
        while True:
            if physical[last].rstrip(" \t").endswith("\\") and last + 1 < len(physical):
                last += 1
            elif last in comment_ends:
                last = comment_ends[last]
            else:
                break
        if last > index:
            parts = [physical[k].rstrip(" \t").removesuffix("\\") for k in range(index, last + 1)]
            lines[index] = " ".join(parts)
            lines[index + 1 : last + 1] = [None] * (last - index)
        index = last + 1
    return code, lines


def _mentions(condition: str, macro: str) -> Iterator[re.Match[str]]:
    """Every occurrence of @p macro as a whole identifier in @p condition."""
    return re.finditer(rf"(?<![A-Za-z0-9_]){macro}(?![A-Za-z0-9_])", condition)


def _names_positively(condition: str, macro: str) -> bool:
    """Whether a preprocessor condition names @p macro other than negated (`!macro`, `!defined(macro)`)."""
    for match in _mentions(condition, macro):
        # Whatever opens the macro's operand (`defined`, parentheses, blanks) stands between it and a `!`.
        before = re.sub(r"(?:defined|[ \t(])*$", "", condition[: match.start()])
        if not before.endswith("!"):
            return True
    return False


def _driver_named(condition: str) -> str | None:
    """The driver a condition names positively (ODBC first, so a nested ODBC group always wins), or None."""
    return next((driver for driver in (ODBC, SQLITE3) if _names_positively(condition, _DRIVER_MACROS[driver])), None)


def _else_condition(condition: str) -> str:
    """The condition an `#else` group stands for: a negated driver macro of its `#if` becomes a plain one."""
    for macro in _DRIVER_MACROS.values():
        if any(_mentions(condition, macro)) and not _names_positively(condition, macro):
            return f"defined({macro})"
    return ""


def driver_region_of_lines(lines: list[str | None]) -> list[str | None]:
    """For each line (index 0 = line 1): the driver named by the innermost enclosing preprocessor group whose
    condition names a driver positively, or None.

    `#ifdef X` and `#elifdef X` name X positively, `#ifndef X` and `#elifndef X` negatively; an `#else` names
    positively what its group's
    opening condition named negatively. @p lines are logical lines (see logical_lines); a conditional directive's
    own line gets the region of the groups around it, a line continuing a directive that of the directive.
    """
    groups: list[tuple[str | None, str]] = []  # per open #if: (driver its current group names, its conditions so far)
    regions: list[str | None] = []

    def innermost(open_groups: list[tuple[str | None, str]]) -> str | None:
        return next((driver for driver, _ in reversed(open_groups) if driver is not None), None)

    for line in lines:
        if line is None:
            regions.append(regions[-1] if regions else None)
            continue
        directive = _CONDITIONAL.match(line)
        if directive is None:
            regions.append(innermost(groups))
            continue
        keyword, condition = directive.group("keyword"), directive.group("condition")
        # An #if is evaluated in the groups it opens in; #elif, #else and #endif belong to their own group.
        regions.append(innermost(groups if keyword in ("if", "ifdef", "ifndef") else groups[:-1]))
        if keyword in ("ifdef", "elifdef"):
            condition = f"defined({condition.strip()})"
        elif keyword in ("ifndef", "elifndef"):
            condition = f"!defined({condition.strip()})"
        if keyword in ("if", "ifdef", "ifndef"):
            groups.append((_driver_named(condition), condition))
        elif groups and keyword in ("elif", "elifdef", "elifndef"):
            # The #else that may follow stands for none of the conditions so far holding.
            groups[-1] = (_driver_named(condition), f"{groups[-1][1]} && {condition}")
        elif groups and keyword == "else":
            groups[-1] = (_driver_named(_else_condition(groups[-1][1])), groups[-1][1])
        elif groups and keyword == "endif":
            groups.pop()
    return regions


def _split_top_level(condition: str, operator: str) -> list[str]:
    """Split @p condition at @p operator (`&&` or `||`) outside parentheses."""
    parts: list[str] = []
    depth, start, i = 0, 0, 0
    while i < len(condition):
        if condition[i] == "(":
            depth += 1
        elif condition[i] == ")":
            depth -= 1
        elif depth == 0 and condition.startswith(operator, i):
            parts.append(condition[start:i])
            start = i + len(operator)
            i += len(operator) - 1
        i += 1
    parts.append(condition[start:])
    return parts


def _parentheses_enclose_all(condition: str) -> bool:
    """Whether the opening parenthesis that starts @p condition closes at its very end."""
    if not (condition.startswith("(") and condition.endswith(")")):
        return False
    depth = 0
    for i, c in enumerate(condition):
        depth += (c == "(") - (c == ")")
        if depth == 0:
            return i == len(condition) - 1
    return False


def odbc_confined(condition: str, when_true: bool = True) -> bool:
    """Whether @p condition being true (or false, when @p when_true is False) implies LIGHTWEIGHT_DRIVER_ODBC.

    Decided purely by structure; what the grammar does not cover (comparisons, function-like macros, an `||`
    with an operand that does not imply ODBC) is not decided and yields False.
    """
    condition = condition.strip()
    while _parentheses_enclose_all(condition):
        condition = condition[1:-1].strip()
    # `||` binds weaker than `&&`. An OR implies ODBC when every operand does; its negation is an AND of negations.
    if len(operands := _split_top_level(condition, "||")) > 1:
        if when_true:
            return all(odbc_confined(o, True) for o in operands)
        return any(odbc_confined(o, False) for o in operands)
    if len(operands := _split_top_level(condition, "&&")) > 1:
        if when_true:
            return any(odbc_confined(o, True) for o in operands)
        return all(odbc_confined(o, False) for o in operands)
    if condition.startswith("!"):
        return odbc_confined(condition[1:], not when_true)
    macro = _DRIVER_MACROS[ODBC]
    atom = rf"defined[ \t]*\([ \t]*{macro}[ \t]*\)|defined[ \t]+{macro}|{macro}"
    return when_true and re.fullmatch(atom, condition) is not None


def odbc_region_of_lines(lines: list[str | None]) -> list[bool]:
    """For each line (index 0 = line 1): whether it is compiled only when LIGHTWEIGHT_DRIVER_ODBC is defined.

    A line is in a region when any enclosing group's current branch implies ODBC (see odbc_confined): either the
    branch's own condition does, or the negation of a condition of an earlier branch of the same group does
    (`#else`, `#elif`). @p lines are logical lines (see logical_lines); a conditional directive's own line gets the
    region of the groups around it, a line continuing a directive that of the directive.
    """
    # Per open #if: (conditions of its earlier branches, condition of its current branch; None in an #else).
    groups: list[tuple[list[str], str | None]] = []
    regions: list[bool] = []

    def confined(open_groups: list[tuple[list[str], str | None]]) -> bool:
        return any(
            (current is not None and odbc_confined(current)) or any(odbc_confined(p, False) for p in earlier)
            for earlier, current in open_groups
        )

    for line in lines:
        if line is None:
            regions.append(regions[-1] if regions else False)
            continue
        directive = _CONDITIONAL.match(line)
        if directive is None:
            regions.append(confined(groups))
            continue
        keyword, condition = directive.group("keyword"), directive.group("condition")
        # An #if is evaluated in the groups it opens in; #elif, #else and #endif belong to their own group.
        regions.append(confined(groups if keyword in ("if", "ifdef", "ifndef") else groups[:-1]))
        if keyword in ("ifdef", "elifdef"):
            condition = f"defined({condition.strip()})"
        elif keyword in ("ifndef", "elifndef"):
            condition = f"!defined({condition.strip()})"
        if keyword in ("if", "ifdef", "ifndef"):
            groups.append(([], condition))
        elif groups and keyword in ("elif", "elifdef", "elifndef", "else"):
            earlier, current = groups[-1]
            groups[-1] = ([*earlier, *([] if current is None else [current])], None if keyword == "else" else condition)
        elif groups and keyword == "endif":
            groups.pop()
    return regions


def find_violations(text: str, exempt: frozenset[str] = frozenset()) -> Iterator[tuple[int, str]]:
    """Yield (line, identifier) for every violation in C++ source text.

    @p exempt names the drivers whose rules the file's allowlist entries lift. ODBC identifiers in a group
    compiled only for the SQLite driver are reported regardless.
    """
    code, lines = logical_lines(text)
    regions = driver_region_of_lines(lines)
    hits: list[tuple[int, int, str]] = []
    for driver, rules in RULES_BY_DRIVER.items():
        for _, pattern in rules:
            for match in pattern.finditer(code):
                line = code.count("\n", 0, match.start()) + 1
                sqlite_only = driver == ODBC and regions[line - 1] == SQLITE3
                if driver in exempt and not sqlite_only:
                    continue
                hits.append((line, match.start("id"), match.group("id")))
    yield from _unique_hits(hits)


def _unique_hits(hits: list[tuple[int, int, str]]) -> Iterator[tuple[int, str]]:
    """Yield (line, identifier) once per (line, offset) of @p hits, in source order."""
    seen: set[tuple[int, int]] = set()
    # At one position the longest match wins: an include's file name over the identifier it starts with.
    for line, offset, ident in sorted(hits, key=lambda hit: (hit[0], hit[1], -len(hit[2]))):
        if (line, offset) in seen:
            continue
        seen.add((line, offset))
        yield line, ident


def find_region_violations(text: str) -> Iterator[tuple[int, str]]:
    """Yield (line, identifier) for every ODBC name, `Odbc::` name and `Odbc/` include of C++ source text that
    does not sit in a region compiled only with ODBC. The caller skips files that are ODBC-only as a whole."""
    code, lines = logical_lines(text)
    regions = odbc_region_of_lines(lines)
    hits: list[tuple[int, int, str]] = []
    for _, pattern in REGION_RULES:
        for match in pattern.finditer(code):
            line = code.count("\n", 0, match.start()) + 1
            if not regions[line - 1]:
                hits.append((line, match.start("id"), match.group("id")))
    yield from _unique_hits(hits)


def parse_allowlist(text: str) -> list[tuple[str, str]]:
    """Parse allowlist text into (driver, path prefix) pairs; `#` starts a comment.

    An entry is `[kind:] prefix`, the kind a driver or `odbc-only`; without a kind it is an ODBC entry.
    """
    entries: list[tuple[str, str]] = []
    for raw in text.splitlines():
        entry = raw.split("#", 1)[0].strip()
        if not entry:
            continue
        driver, prefix = ODBC, entry
        if (qualified := re.fullmatch(r"(?P<driver>[a-z0-9-]+)[ \t]*:[ \t]*(?P<prefix>\S.*)", entry)) is not None:
            driver, prefix = qualified.group("driver"), qualified.group("prefix")
        if driver not in ALLOWLIST_KINDS:
            raise ValueError(f"unknown driver '{driver}' in allowlist entry '{entry}'")
        entries.append((driver, prefix.replace("\\", "/")))
    return entries


def load_allowlist(path: Path) -> list[tuple[str, str]]:
    """Read (driver, path prefix) pairs from the allowlist file."""
    return parse_allowlist(path.read_text(encoding="utf-8"))


def exemptions(relative: str, allowlist: list[tuple[str, str]]) -> frozenset[str]:
    """The kinds the allowlist lifts for the file at @p relative: the drivers whose rules it is exempt from, and
    `odbc-only` for a file CMake compiles only with ODBC (such a file is also exempt from the ODBC rules)."""
    kinds = frozenset(kind for kind, prefix in allowlist if relative.startswith(prefix))
    return kinds | {ODBC} if ODBC_ONLY in kinds else kinds


def region_self_test() -> int:
    """Check the ODBC region rule: snippets against find_region_violations, and a temporary tree, so the
    allowlist plumbing is covered as well. Returns the number of failures."""
    odbc = "LIGHTWEIGHT_DRIVER_ODBC"
    # (name, snippet, expected identifiers)
    snippets = [
        ("an ODBC name outside a region", "SQLHSTMT h;\n", ["SQLHSTMT"]),
        ("an ODBC name inside #if defined", f"#if defined({odbc})\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name after the region ended", f"#if defined({odbc})\n#endif\nSQL_NULL_DATA;\n", ["SQL_NULL_DATA"]),
        ("an Odbc:: name outside a region", "Driver::Odbc::Statement s;\n", ["Odbc::Statement"]),
        ("an Odbc:: name inside a region", f"#ifdef {odbc}\nDriver::Odbc::Statement s;\n#endif\n", []),
        ("an Odbc enumerator is no qualified name", "auto id = SqlDriverId::Odbc;\n", []),
        ("an Odbc include outside a region", '#include "Driver/Odbc/Handles.hpp"\n', ["Driver/Odbc/Handles.hpp"]),
        ("an Odbc include inside a region", f'#if defined({odbc})\n#include "Driver/Odbc/Handles.hpp"\n#endif\n', []),
        ("a neutral include", '#include "Driver/Concept.hpp"\n', []),
        ("an ODBC name in #if !defined", f"#if !defined({odbc})\nSQLHSTMT h;\n#endif\n", ["SQLHSTMT"]),
        ("an ODBC name in the #else of #if !defined", f"#if !defined({odbc})\n#else\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in the #else of #if defined", f"#if defined({odbc})\n#else\nSQLHSTMT h;\n#endif\n", ["SQLHSTMT"]),
        ("an ODBC name in the #else of #ifndef", f"#ifndef {odbc}\n#else\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in #ifdef", f"#ifdef {odbc}\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in #ifndef", f"#ifndef {odbc}\nSQLHSTMT h;\n#endif\n", ["SQLHSTMT"]),
        ("an ODBC name in #if defined && more", f"#if defined(X) && defined({odbc})\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in #if X && !defined", f"#if defined(X) && !defined({odbc})\nSQLHSTMT h;\n#endif\n", ["SQLHSTMT"]),
        ("an ODBC name in #if defined || other", f"#if defined({odbc}) || defined(X)\nSQLHSTMT h;\n#endif\n", ["SQLHSTMT"]),
        ("an ODBC name in #if defined || defined", f"#if defined({odbc}) || defined({odbc})\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in #if !defined || !defined, #else", f"#if !defined({odbc}) || !defined(X)\n#else\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in #if defined && defined, #else", f"#if defined({odbc}) && defined(X)\n#else\nSQLHSTMT h;\n#endif\n", ["SQLHSTMT"]),
        ("an ODBC name in a parenthesised #if", f"#if (defined({odbc}))\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in #if with a spaced defined", f"#  if defined ( {odbc} ) && X\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in #if defined without parentheses", f"#if defined {odbc}\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in #if comparing the macro", f"#if {odbc} == 1\nSQLHSTMT h;\n#endif\n", ["SQLHSTMT"]),
        ("an ODBC name in a nested group of a region", f"#if defined({odbc})\n#if defined(X)\nSQLHSTMT h;\n#endif\n#endif\n", []),
        ("an ODBC name in an #elif after a region", f"#if defined({odbc})\n#elif defined(X)\nSQLHSTMT h;\n#endif\n", ["SQLHSTMT"]),
        ("an ODBC name in an #elif naming ODBC", f"#if defined(X)\n#elif defined({odbc})\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in an #elifdef naming ODBC", f"#if defined(X)\n#elifdef {odbc}\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in the #else after #if !ODBC and #elif", f"#if !defined({odbc})\n#elif defined(X)\n#else\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in an #elif of #if !ODBC", f"#if !defined({odbc})\n#elif defined(X)\nSQLHSTMT h;\n#endif\n", []),
        ("an ODBC name in an #else of #if X", f"#if defined(X)\n#else\nSQLHSTMT h;\n#endif\n", ["SQLHSTMT"]),
        ("an ODBC name in a region's #else group", f"#if defined({odbc})\n#if defined(X)\n#else\nSQLHSTMT h;\n#endif\n#endif\n", []),
        ("an ODBC name in a comment", "// SQLHSTMT\n/* Odbc::Statement */\n", []),
        ("an ODBC name in a string", 'auto s = "SQLHSTMT";\n', []),
        ("an ODBC call outside a region", "auto r = SQLFetch(h);\n", ["SQLFetch"]),
        ("an ODBC header outside a region", "#include <sqlext.h>\n", ["sqlext.h"]),
        ("an Odbc include after a comment", '/* x */ #include "Driver/Odbc/Handles.hpp"\n', ["Driver/Odbc/Handles.hpp"]),
        (
            "an Odbc include after a comment, in a region",
            f'#if defined({odbc})\n/* x */ #include "Driver/Odbc/Handles.hpp"\n#endif\n',
            [],
        ),
        # A directive goes on past a backslash, and up to the end of a block comment it holds.
        ("a condition continued by a backslash", f"#if defined(X) \\\n  && defined({odbc})\nSQLHSTMT h;\n#endif\n", []),
        ("a condition continued by a comment", f"#if defined(X) /* a\n b */ && defined({odbc})\nSQLHSTMT h;\n#endif\n", []),
        (
            "a condition widened by a comment's continuation",
            f"#if defined({odbc}) /* a\n b */ || defined(X)\nSQLHSTMT h;\n#endif\n",
            ["SQLHSTMT"],
        ),
        ("a one-line comment ends no directive", f"#if defined({odbc}) /* a */\nSQLHSTMT h;\n#endif\n", []),
        # A conditional directive's own names are judged by the groups around it.
        ("an ODBC name in an #if inside a region", f"#if defined({odbc})\n#if SQL_ODBC_VER >= 3\n#endif\n#endif\n", []),
        ("an ODBC name in an #if outside a region", "#if SQL_ODBC_VER >= 3\n#endif\n", ["SQL_ODBC_VER"]),
        ("an ODBC name in an #elif of a region", f"#if defined({odbc})\n#elif SQL_ODBC_VER >= 3\n#endif\n", ["SQL_ODBC_VER"]),
        (
            "an ODBC name in an #elif nested in a region",
            f"#if defined({odbc})\n#if defined(X)\n#elif SQL_ODBC_VER >= 3\n#endif\n#endif\n",
            [],
        ),
        # By design: an identifier that merely starts with Odbc is no ODBC reference (a neutral fallback such as
        # DriverSet.hpp's OdbcDrivers names both branches); only Odbc:: names, Odbc/ includes and ODBC API names are.
        ("an Odbc-prefixed neutral name", "using OdbcDrivers = DriverList<>;\n", []),
    ]
    failures = 0
    for name, snippet, expected in snippets:
        found = [ident for _, ident in find_region_violations(snippet)]
        if found != expected:
            print(f"self-test FAILED: region rule '{name}' reported {found}, expected {expected}", file=sys.stderr)
            failures += 1
    lines = [line for line, _ in find_region_violations(f"int a;\n#if defined({odbc})\nSQLHSTMT h;\n#endif\nSQLHDBC d;\n")]
    if lines != [5]:
        print(f"self-test FAILED: region rule line numbers {lines}, expected [5]", file=sys.stderr)
        failures += 1
    # Lines after a continued directive keep their numbers.
    continued = f"#if defined(X) \\\n && defined({odbc}) /* a\n b */\nSQLHSTMT h;\n#endif\nSQLHDBC d;\n"
    if (lines := [line for line, _ in find_region_violations(continued)]) != [6]:
        print(f"self-test FAILED: region rule line numbers after a continued directive {lines}, expected [6]", file=sys.stderr)
        failures += 1
    # A temporary tree: the same name in a plain file, in a region, in an odbc-only file and in the ODBC driver.
    allowlist = parse_allowlist("odbc-only: Driver/Odbc/\nodbc-only: Backup/Restore.cpp  # compiled only with ODBC\nDataBinder/Leaf.hpp\n")
    files = {
        "Plain.cpp": "SQLHSTMT h;\n",
        "Guarded.cpp": f"#if defined({odbc})\nSQLHSTMT h;\n#endif\n",
        "Driver/Odbc/Statement.cpp": "SQLHSTMT h;\n#include \"Driver/Odbc/Handles.hpp\"\n",
        "Backup/Restore.cpp": "SQLHSTMT h; Odbc::Statement s;\n",
        "DataBinder/Leaf.hpp": "SQLHSTMT h;\n",
    }
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for relative, text in files.items():
            (root / relative).parent.mkdir(parents=True, exist_ok=True)
            (root / relative).write_text(text, encoding="utf-8")
        reported = sorted({relative for relative, _, _ in scan_region_violations(root, allowlist)})
        # The plain ODBC allowlist entry does not lift the region rule; the old rule still honours it.
        old_rule = sorted({r for r, _, _ in scan_violations(root, allowlist)})
    if reported != ["DataBinder/Leaf.hpp", "Plain.cpp"]:
        print(f"self-test FAILED: region rule on a tree reported {reported}", file=sys.stderr)
        failures += 1
    if old_rule != ["Guarded.cpp", "Plain.cpp"]:
        print(f"self-test FAILED: ODBC rule on a tree reported {old_rule}", file=sys.stderr)
        failures += 1
    return failures + command_line_self_test()


def command_line_self_test() -> int:
    """Run the script as CI does, on temporary trees: the exit status is 1 for a violation of either rule (the
    region rule's included, unless --warn-odbc-regions), and 0 for a clean tree. Returns the number of failures."""
    odbc = "LIGHTWEIGHT_DRIVER_ODBC"
    # (name, files, extra arguments, expected exit status)
    cases = [
        (
            "a clean tree",
            {"Driver/Odbc/S.cpp": "SQLHSTMT h;\n", "Clean.cpp": f"#if defined({odbc})\n#include \"Driver/Odbc/S.hpp\"\n#endif\n"},
            [],
            0,
        ),
        ("a driver rule violation", {"Driver/Odbc/S.cpp": "SQLHSTMT h;\n", "Plain.cpp": "sqlite3_open(p, &db);\n"}, [], 1),
        ("a region rule violation", {"Driver/Odbc/S.cpp": "SQLHSTMT h;\n", "Leaf.hpp": "SQLHSTMT h;\n"}, [], 1),
        (
            "a region rule violation, only warned",
            {"Driver/Odbc/S.cpp": "SQLHSTMT h;\n", "Leaf.hpp": "SQLHSTMT h;\n"},
            ["--warn-odbc-regions"],
            0,
        ),
    ]
    failures = 0
    for name, files, arguments, expected in cases:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "tree"
            for relative, text in files.items():
                (root / relative).parent.mkdir(parents=True, exist_ok=True)
                (root / relative).write_text(text, encoding="utf-8")
            allowlist = Path(directory) / "allowlist.txt"
            allowlist.write_text("odbc-only: Driver/Odbc/\nLeaf.hpp\n", encoding="utf-8")
            command = [sys.executable, str(Path(__file__).resolve()), "--root", str(root), "--allowlist", str(allowlist)]
            status = subprocess.run([*command, *arguments], capture_output=True, text=True, check=False).returncode
        if status != expected:
            print(f"self-test FAILED: command line on {name} exited {status}, expected {expected}", file=sys.stderr)
            failures += 1
    return failures


def self_test() -> int:
    """Check the scanner against in-memory snippets."""
    reported = {
        "type": "SQLHSTMT stmt = nullptr;\n",
        "signed char type": "SQLSCHAR c = 0;\n",
        "unsigned char type": "SQLUCHAR c = 0;\n",
        "tchar type": "SQLTCHAR c = 0;\n",
        "window handle type": "SQLHWND w = nullptr;\n",
        "real type": "SQLREAL r = 0;\n",
        "double type": "SQLDOUBLE d = 0;\n",
        "float type": "SQLFLOAT f = 0;\n",
        "constant": "if (ind == SQL_NULL_DATA) {}\n",
        "call": "auto r = SQLBindCol(h, 1, 0, nullptr, 0, nullptr);\n",
        "include": "#include <sqlext.h>\n",
        "quoted include": '#include "sql.h"\n',
        "spaced call": "SQLFetch (h);\n",
        "after literal": 'auto s = "x"; SQLHSTMT h;\n',
        "after char": "auto c = '\"'; SQLHSTMT h;\n",
        "after digit separator": "auto n = 1'000; SQLHSTMT h;\n",
        "after hex separators": "auto m = 0xFF'FF'FF; SQLHSTMT a;\n",
        "after hex separator, letter group": "auto m = 0x1'AB; SQLHDBC b;\n",
        "after binary separator": "auto m = 0b1010'1010; SQLHDBC b;\n",
        "after decimal separators": "auto m = 1'000'000; SQL_NULL_DATA;\n",
        "after suffixed numbers": "auto m = 1'000ull; auto d = 1.5e+3f; auto o = 0'7; SQLHSTMT h;\n",
        "after prefixed char literal": "auto c = u8'x'; SQLHSTMT h;\n",
        "after escaped quote char": "auto c = '\\''; SQLHSTMT h;\n",
        "quoted include after a comment": '/* x */ #include "sql.h"\n',
    }
    clean = {
        "line comment": "// SQLHSTMT SQL_NULL_DATA SQLBindCol(\n",
        "block comment": "/* SQLHSTMT\n SQL_NULL_DATA\n SQLBindCol( */\n",
        "string literal": 'auto s = "SQLHSTMT SQL_NULL_DATA SQLBindCol(";\n',
        "escaped string": 'auto s = "\\" SQLHSTMT \\" SQL_NULL_DATA";\n',
        "char literal": "auto c = 'SQL_X';\n",
        "char literal after number": "auto c = 1 + 'S'; auto s = \"SQLHSTMT\";\n",
        "char literal after identifier with digits": "auto c = x1 + 'SQL_X';\n",
        "raw string": 'auto s = R"(SQLHSTMT " SQL_NULL_DATA)";\n',
        "raw string with delimiter": 'auto s = u8R"x(SQLBindCol( )" SQLHSTMT)x";\n',
        "multi-line raw string": 'auto s = R"(\nSQLHSTMT\n)";\n',
        "embedded SQL_": "int MY_SQL_THING = 0;\n",
        "neutral names": "SqlHandleOwnership o; SQLiteFormatter f; SqliteConnectionSettings s; SQLITE;\n",
        "longer identifier": "int SQLHSTMTX = SQLRETURNED;\n",
        "longer type-like identifiers": "int SQLDOUBLED = SQLFLOATING + SQLREALM + SQLHWNDS + SQLXCHAR;\n",
    }
    failures = 0
    for name, snippet in reported.items():
        if not list(find_violations(snippet)):
            print(f"self-test FAILED: '{name}' not reported: {snippet!r}", file=sys.stderr)
            failures += 1
    for name, snippet in clean.items():
        if hits := list(find_violations(snippet)):
            print(f"self-test FAILED: '{name}' reported {hits}: {snippet!r}", file=sys.stderr)
            failures += 1
    # (name, path relative to src/Lightweight, snippet, expected identifiers) against a two-driver allowlist.
    allowlist = parse_allowlist("Driver/Odbc/  # odbc\nDataBinder/Primitives.\nsqlite3: Driver/Sqlite3/  # sqlite3\n")
    sqlite_group = "#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)\nauto n = SQL_NULL_DATA;\n#endif\nauto m = SQL_NULL_DATA;\n"
    nested_odbc_group = (
        "#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)\n"
        "#if defined(LIGHTWEIGHT_DRIVER_ODBC)\nauto n = SQL_NULL_DATA;\n#endif\n"
        "#endif\n"
    )
    by_path = [
        ("sqlite3.h include outside the driver", "SqlStatement.cpp", "#include <sqlite3.h>\n", ["sqlite3.h"]),
        ("quoted sqlite3.h include", "SqlStatement.cpp", '#include "sqlite3.h"\n', ["sqlite3.h"]),
        ("sqlite3 call outside the driver", "SqlStatement.cpp", "sqlite3_bind_int64(s, 1, 2);\n", ["sqlite3_bind_int64"]),
        ("sqlite3 constant outside the driver", "SqlStatement.cpp", "auto d = SQLITE_STATIC;\n", ["SQLITE_STATIC"]),
        (
            "bare sqlite3 types outside the driver",
            "SqlConnection.cpp",
            "sqlite3* db; sqlite3_stmt* s;\n",
            ["sqlite3", "sqlite3_stmt"],
        ),
        ("sqlite3 include in the driver", "Driver/Sqlite3/Statement.cpp", "#include <sqlite3.h>\n", []),
        ("sqlite3 call in the driver", "Driver/Sqlite3/Statement.cpp", "sqlite3_bind_int64(s, 1, 2);\n", []),
        ("sqlite3 constant in the driver", "Driver/Sqlite3/Statement.cpp", "auto d = SQLITE_STATIC;\n", []),
        ("ODBC type in the sqlite3 driver", "Driver/Sqlite3/Statement.cpp", "SQLLEN n = 0;\n", ["SQLLEN"]),
        ("sqlite3 call in the ODBC driver", "Driver/Odbc/Statement.cpp", "sqlite3_open(p, &db);\n", ["sqlite3_open"]),
        (
            "driver-neutral SQLite names",
            "SqlConnection.cpp",
            "auto t = SqlServerType::SQLITE; SqliteConnectInfo i; Sqlite3::Driver d;\n"
            "#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)\n#endif\nauto s = \"sqlite3_open\";\n",
            [],
        ),
        ("ODBC in a SQLite-only group of an ODBC-allowlisted file", "Driver/Odbc/Statement.cpp", sqlite_group, ["SQL_NULL_DATA"]),
        ("ODBC in a nested ODBC group of a SQLite-only group", "Driver/Odbc/Statement.cpp", nested_odbc_group, []),
        (
            "ODBC in the #else of a SQLite-only group",
            "Driver/Odbc/Statement.cpp",
            "#ifdef LIGHTWEIGHT_DRIVER_SQLITE3\n#else\nauto n = SQL_NULL_DATA;\n#endif\n",
            [],
        ),
        (
            "ODBC in the #else of a not-SQLite group",
            "Driver/Odbc/Statement.cpp",
            "#ifndef LIGHTWEIGHT_DRIVER_SQLITE3\n#else\nauto n = SQL_NULL_DATA;\n#endif\n",
            ["SQL_NULL_DATA"],
        ),
        (
            "ODBC in a negated SQLite group",
            "Driver/Odbc/Statement.cpp",
            "#if !defined(LIGHTWEIGHT_DRIVER_SQLITE3)\nauto n = SQL_NULL_DATA;\n#endif\n",
            [],
        ),
        (
            "ODBC in a parenthesised negated SQLite group",
            "Driver/Odbc/Statement.cpp",
            "#if !(defined(LIGHTWEIGHT_DRIVER_SQLITE3))\nauto n = SQL_NULL_DATA;\n#endif\n",
            [],
        ),
        (
            "ODBC in a spaced negated SQLite group",
            "Driver/Odbc/Statement.cpp",
            "#if ! defined ( LIGHTWEIGHT_DRIVER_SQLITE3 )\nauto n = SQL_NULL_DATA;\n#endif\n",
            [],
        ),
        (
            "ODBC in an #elifdef naming SQLite",
            "Driver/Odbc/Statement.cpp",
            "#if defined(X)\n#elifdef LIGHTWEIGHT_DRIVER_SQLITE3\nSQLLEN n;\n#endif\n",
            ["SQLLEN"],
        ),
        (
            "ODBC in an #elifndef naming SQLite",
            "Driver/Odbc/Statement.cpp",
            "#if defined(X)\n#elifndef LIGHTWEIGHT_DRIVER_SQLITE3\nSQLLEN n;\n#endif\n",
            [],
        ),
        (
            "ODBC in the #else of an #elifndef naming SQLite",
            "Driver/Odbc/Statement.cpp",
            "#if defined(X)\n#elifndef LIGHTWEIGHT_DRIVER_SQLITE3\n#else\nSQLLEN n;\n#endif\n",
            ["SQLLEN"],
        ),
        (
            "ODBC in an #if nested in a SQLite-only group",
            "Driver/Odbc/Statement.cpp",
            "#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)\n#if SQL_ODBC_VER >= 3\n#endif\n#endif\n",
            ["SQL_ODBC_VER"],
        ),
        (
            "ODBC in an #elif of a SQLite-only group",
            "Driver/Odbc/Statement.cpp",
            "#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)\n#elif SQL_ODBC_VER >= 3\n#endif\n",
            [],
        ),
        (
            "ODBC in an #elif naming SQLite",
            "DataBinder/Primitives.hpp",
            "#if defined(X)\n#elif defined(LIGHTWEIGHT_DRIVER_SQLITE3)\nSQLLEN n;\n#endif\n",
            ["SQLLEN"],
        ),
    ]
    for name, relative, snippet, expected in by_path:
        found = [ident for _, ident in find_violations(snippet, exemptions(relative, allowlist))]
        if found != expected:
            print(f"self-test FAILED: '{name}' ({relative}) reported {found}, expected {expected}", file=sys.stderr)
            failures += 1
    group_lines = [line for line, _ in find_violations(sqlite_group, frozenset({ODBC}))]
    if group_lines != [2]:
        print(f"self-test FAILED: SQLite-only group lines {group_lines}, expected [2]", file=sys.stderr)
        failures += 1
    try:
        parse_allowlist("mysql: Foo/\n")
        print("self-test FAILED: allowlist entry for an unknown driver accepted", file=sys.stderr)
        failures += 1
    except ValueError:
        pass
    lines = [line for line, _ in find_violations("/* a\nb */\nint x;\nSQLHSTMT h;\n")]
    if lines != [4]:
        print(f"self-test FAILED: line numbers {lines}, expected [4]", file=sys.stderr)
        failures += 1
    failures += region_self_test()
    if failures:
        return 1
    print("self-test ok")
    return 0


def scan_tree(
    root: Path, allowlist: list[tuple[str, str]], rule: str
) -> Iterator[tuple[str, int, str]]:
    """Yield (path relative to @p root, line, identifier) for every violation of @p rule in the tree:
    `drivers` (the per-driver confinement) or `regions` (the ODBC region rule, which skips `odbc-only:` files)."""
    for path in sorted(root.rglob("*")):
        if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
            continue
        relative = path.relative_to(root).as_posix()
        exempt = exemptions(relative, allowlist)
        if rule == "regions" and ODBC_ONLY in exempt:
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        found = find_region_violations(text) if rule == "regions" else find_violations(text, exempt)
        for line, ident in found:
            yield relative, line, ident


def scan_violations(root: Path, allowlist: list[tuple[str, str]]) -> Iterator[tuple[str, int, str]]:
    """The per-driver violations of the tree."""
    return scan_tree(root, allowlist, "drivers")


def scan_region_violations(root: Path, allowlist: list[tuple[str, str]]) -> Iterator[tuple[str, int, str]]:
    """The ODBC region rule's violations of the tree."""
    return scan_tree(root, allowlist, "regions")


def count_source_files(root: Path) -> int:
    """The number of C++ source files below @p root."""
    return sum(1 for path in root.rglob("*") if path.suffix in SOURCE_SUFFIXES and path.is_file())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", default=DEFAULT_ROOT, metavar="DIR", help=f"tree to check (default: {DEFAULT_ROOT})")
    parser.add_argument(
        "--allowlist",
        default=DEFAULT_ALLOWLIST,
        metavar="FILE",
        help=f"[kind:] path prefixes relative to --root exempt from that driver's rules, or odbc-only (default: {DEFAULT_ALLOWLIST})",
    )
    parser.add_argument(
        "--warn-odbc-regions",
        action=argparse.BooleanOptionalAction,
        default=False,
        help="only report a summary of the ODBC region rule's violations instead of failing on them (default: off)",
    )
    parser.add_argument(
        "--report-odbc-regions",
        action="store_true",
        help="list every violation of the ODBC region rule, with counts per file, and exit 0",
    )
    parser.add_argument("--self-test", action="store_true", help="run the scanner's own tests and exit")
    args = parser.parse_args()

    if args.self_test:
        return self_test()

    root = (REPO_ROOT / args.root).resolve()
    allowlist_path = REPO_ROOT / args.allowlist
    if not root.is_dir():
        print(f"error: root '{args.root}' is not a directory", file=sys.stderr)
        return 2
    if not allowlist_path.is_file():
        print(f"error: allowlist '{args.allowlist}' not found", file=sys.stderr)
        return 2
    try:
        allowed = load_allowlist(allowlist_path)
    except ValueError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2

    def shown(relative: str) -> str:
        return (Path(args.root) / relative).as_posix()

    region_hits = list(scan_region_violations(root, allowed))
    if args.report_odbc_regions:
        per_file: dict[str, int] = {}
        for relative, line, ident in region_hits:
            print(f"{shown(relative)}:{line}: {ident}")
            per_file[relative] = per_file.get(relative, 0) + 1
        print(f"\nper file ({len(region_hits)} violation(s) in {len(per_file)} file(s)):")
        for relative, count in sorted(per_file.items(), key=lambda item: (-item[1], item[0])):
            print(f"{count:6d}  {shown(relative)}")
        return 0

    checked = count_source_files(root)
    violations = 0
    for relative, line, ident in scan_violations(root, allowed):
        print(f"{shown(relative)}:{line}: {ident}")
        violations += 1
    if not args.warn_odbc_regions:
        for relative, line, ident in region_hits:
            print(f"{shown(relative)}:{line}: {ident} (outside a LIGHTWEIGHT_DRIVER_ODBC region)")
            violations += 1
    elif region_hits:
        files = len({relative for relative, _, _ in region_hits})
        print(
            f"warning: {len(region_hits)} ODBC reference(s) in {files} file(s) lie outside a "
            "LIGHTWEIGHT_DRIVER_ODBC region (see --report-odbc-regions).",
            file=sys.stderr,
        )

    if violations:
        print(f"\n{violations} driver reference(s) outside their driver in {checked} checked file(s).", file=sys.stderr)
        return 1
    print(f"OK: {checked} file(s) checked, no driver API outside its driver.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
