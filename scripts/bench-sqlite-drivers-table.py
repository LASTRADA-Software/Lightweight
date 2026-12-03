#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Render the native SQLite3 driver against ODBC + SQLite3 as one Markdown table.

    bench-sqlite-drivers-table.py --equalised JSON --defaults JSON [--machine TEXT] [--preset TEXT]
                                  [--commit TEXT] [--date TEXT] [--cause "<case>/<storage>=<text>"]...
    bench-sqlite-drivers-table.py --self-test

Both inputs are written by LightweightSqliteDriverBenchmark --json: the --equalised one by a run with the
two setup pragmas (the default), the --defaults one by a run with --driver-defaults. Both runs must have the
same cases, --rows, --runs, --warmup and SQLite versions.

The table has one row per case and storage (in the order of the equalised file): the minimum over the runs of
each driver in milliseconds, of the equalised run (the two time columns say so), and native / ODBC of the minima
for the equalised run and for the driver-defaults run. A ratio above 1 (unrounded) is marked with a dagger, and
every marked row is listed in a footnote with its cause; a ratio above 1 that would print as 1.00 is printed
with three decimals, so a marked ratio never reads 1.00. The JSON does not record the build
preset, the commit or the date, so those come from --preset, --commit and --date (default: today); a preset or
machine that was not given reads "not given", and without --commit the header has no commit line. A cause is
given per row with --cause "<case>/<storage>=<text>" (repeatable, e.g.
"stmt_insert_single_autocommit/file=PRAGMA synchronous"); a marked row without one reads "cause not given", and
a --cause that names no marked row is an error.

A run made with --odbc-synchronous or --native-synchronous records that level in the JSON. The equalised column
accepts only "off" there (what its setup pragmas set anyway), the driver-defaults column none, since either
would make the column hold something other than its label says; an accepted explicit level is printed in the
header.

Exit codes: 0 table printed, 2 usage or input error (including inputs that differ in case set, rows, runs,
warm-up, SQLite versions or settings mode, and an explicit synchronous level that contradicts the column).
"""

import argparse
import datetime
import io
import json
import os
import sys
import tempfile

MARK = "†"
NOT_GIVEN = "not given"
BULK_NOTE = "the `stmt_bulk_*`, `mapper_create_all@N` and `mapper_query_all@N` cases run at 1000 and 100000 rows"
COLUMNS = (
    "case",
    "storage",
    "ODBC min, equalised (ms)",
    "native min, equalised (ms)",
    "native/ODBC equalised",
    "native/ODBC driver defaults",
)


class InputError(Exception):
    """The inputs cannot be rendered (exit code 2)."""


def is_number(value):
    """True for an int or float run time; bool is an int in Python but never a time."""
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def read_result(path, expected_mode):
    """The parsed benchmark JSON at @p path, checked for the fields the table needs."""
    try:
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
        versions = data["sqlite_version"]
        header = {
            "odbc_version": versions["odbc"],
            "native_version": versions["native"],
            "rows": data["rows"],
            "runs": data["runs"],
            "warmup": data["warmup"],
            "mode": data["settings"]["mode"],
            "odbc_synchronous": data["settings"].get("odbc_synchronous"),
            "native_synchronous": data["settings"].get("native_synchronous"),
        }
        cases = {}
        for key, samples in data["cases"].items():
            name, _, storage = key.rpartition("@")
            odbc = samples["odbc_ns"]
            native = samples["native_ns"]
            for side, values in (("odbc_ns", odbc), ("native_ns", native)):
                if not isinstance(values, list) or not values or not all(is_number(v) for v in values):
                    raise InputError(f"{path}: case {key}: {side} is not a non-empty list of numbers")
            if not name or storage not in ("file", "memory"):
                raise InputError(f"{path}: case key {key!r} is not <case>@file|memory")
            cases[key] = (name, storage, min(odbc), min(native))
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
        raise InputError(f"cannot read benchmark output {path}: {type(e).__name__}: {e}") from e
    if not cases:
        raise InputError(f"{path}: no cases")
    if header["mode"] != expected_mode:
        raise InputError(f"{path}: settings mode is {header['mode']!r}, expected {expected_mode!r}")
    check_synchronous(path, header)
    return header, cases


# The explicit synchronous level each column accepts: the equalised run sets OFF itself, the driver-defaults run
# must leave each driver's default alone.
ACCEPTED_SYNCHRONOUS = {"equalised": (None, "off"), "driver-defaults": (None,)}


def check_synchronous(path, header):
    """Raises InputError when an explicit synchronous level of @p header contradicts its settings mode."""
    accepted = ACCEPTED_SYNCHRONOUS.get(header["mode"], (None,))
    for side in ("odbc_synchronous", "native_synchronous"):
        if header.get(side) not in accepted:
            raise InputError(f"{path}: {side} is {header.get(side)!r}, which contradicts the {header['mode']} column")


def check_comparable(equalised, defaults):
    """Raises InputError naming every way the two results differ."""
    (head_eq, cases_eq), (head_df, cases_df) = equalised, defaults
    problems = []
    if set(cases_eq) != set(cases_df):
        only_eq = sorted(set(cases_eq) - set(cases_df))
        only_df = sorted(set(cases_df) - set(cases_eq))
        problems.append(f"case sets differ (only in --equalised: {only_eq or 'none'}; only in --defaults: {only_df or 'none'})")
    for field, label in (
        ("rows", "rows"),
        ("runs", "runs"),
        ("warmup", "warm-up"),
        ("odbc_version", "ODBC SQLite version"),
        ("native_version", "native SQLite version"),
    ):
        if head_eq[field] != head_df[field]:
            problems.append(f"{label} differ (--equalised: {head_eq[field]}, --defaults: {head_df[field]})")
    if problems:
        raise InputError("the two benchmark outputs are not comparable: " + "; ".join(problems))


def ratio_text(native_ns, odbc_ns):
    """(text, marked): native / odbc at two decimals, marked when the unrounded ratio is above 1.

    A marked ratio that rounds to 1.00 is printed with three decimals (at least 1.001), so it never reads 1.00.
    """
    if odbc_ns <= 0:
        raise InputError("a minimum of 0 ns cannot be a ratio denominator")
    ratio = native_ns / odbc_ns
    marked = ratio > 1.0
    text = f"{ratio:.2f}"
    if marked and text == "1.00":
        text = max(f"{ratio:.3f}", "1.001")
    return (f"{text} {MARK}" if marked else text), marked


def parse_causes(causes):
    """{'<case>/<storage>': text} from the --cause values."""
    result = {}
    for cause in causes:
        key, separator, text = cause.partition("=")
        if not separator or "/" not in key or not text.strip():
            raise InputError(f'--cause {cause!r} is not "<case>/<storage>=<text>"')
        if key in result:
            raise InputError(f"--cause given twice for {key}")
        result[key] = text.strip()
    return result


def render(equalised, defaults, machine=None, preset=None, commit=None, date=None, causes=()):
    """The Markdown text (ending in a newline) for two comparable results."""
    check_comparable(equalised, defaults)
    head, cases_eq = equalised
    head_df, cases_df = defaults
    cause_of = parse_causes(causes)

    def given(value):
        return value if value else NOT_GIVEN

    lines = [
        f"- SQLite: ODBC {head['odbc_version']}, native {head['native_version']}",
        f"- Rows: {head['rows']} ({BULK_NOTE})",
        f"- Runs: {head['runs']}",
        f"- Warm-up: {head['warmup']}",
        f"- Build preset: {given(preset)}",
    ]
    if commit:
        lines.append(f"- Commit: {commit}")
    lines += [
        f"- Date: {date or datetime.date.today().isoformat()}",
        f"- Machine: {given(machine)}",
    ]
    for label, header in (("equalised", head), ("driver defaults", head_df)):
        for side, driver in (("odbc_synchronous", "ODBC"), ("native_synchronous", "native")):
            if header.get(side):
                lines.append(f"- Explicit synchronous level, {label} run, {driver}: {header[side]}")
    lines += [
        "",
        "| " + " | ".join(COLUMNS) + " |",
        "|" + "|".join(["---", "---", "---:", "---:", "---:", "---:"]) + "|",
    ]
    marked = []
    for key, (name, storage, odbc_ns, native_ns) in cases_eq.items():
        eq_text, eq_marked = ratio_text(native_ns, odbc_ns)
        _, _, df_odbc_ns, df_native_ns = cases_df[key]
        df_text, df_marked = ratio_text(df_native_ns, df_odbc_ns)
        lines.append(
            f"| {name} | {storage} | {odbc_ns / 1e6:.3f} | {native_ns / 1e6:.3f} | {eq_text} | {df_text} |"
        )
        if eq_marked or df_marked:
            which = " and ".join(
                label for label, flag in (("equalised", eq_marked), ("driver defaults", df_marked)) if flag
            )
            marked.append((f"{name}/{storage}", which))

    unknown = sorted(set(cause_of) - {row for row, _ in marked})
    if unknown:
        raise InputError(f"--cause names no row marked {MARK}: {', '.join(unknown)}")
    if marked:
        lines += ["", f"{MARK} native took longer than ODBC (native/ODBC above 1):", ""]
        for row, which in marked:
            lines.append(f"- {MARK} `{row}` ({which}): cause: {cause_of.get(row, 'cause not given')}")
    return "\n".join(lines) + "\n"


def fixture(
    odbc, native, mode, versions=("3.45.1", "3.50.4"), rows=20000, cases=None, runs=15, warmup=1, sync=(None, None)
):
    """A parsed result built from {key: (odbc_ns, native_ns)} samples, as read_result would return it."""
    cases = cases or {}
    parsed = {}
    for key, (odbc_ns, native_ns) in cases.items():
        name, _, storage = key.rpartition("@")
        parsed[key] = (name, storage, min(odbc_ns), min(native_ns))
    header = {
        "odbc_version": versions[0],
        "native_version": versions[1],
        "rows": rows,
        "runs": runs,
        "warmup": warmup,
        "mode": mode,
        "odbc_synchronous": sync[0],
        "native_synchronous": sync[1],
    }
    return header, parsed


SELF_TEST_EXPECTED = f"""\
- SQLite: ODBC 3.45.1, native 3.50.4
- Rows: 20000 ({BULK_NOTE})
- Runs: 15
- Warm-up: 1
- Build preset: clangcl-release-dual
- Commit: abc1234
- Date: 2026-12-02
- Machine: test box

| case | storage | ODBC min, equalised (ms) | native min, equalised (ms) | native/ODBC equalised | native/ODBC driver defaults |
|---|---|---:|---:|---:|---:|
| stmt_insert_single_autocommit | file | 4.000 | 2.000 | 0.50 | 1.25 {MARK} |
| mapper_query_all@1000 | memory | 3.000 | 3.000 | 1.00 | 0.80 |

{MARK} native took longer than ODBC (native/ODBC above 1):

- {MARK} `stmt_insert_single_autocommit/file` (driver defaults): cause: PRAGMA synchronous
"""


def self_test():
    """Renders a two-case fixture and compares the full text; mismatched inputs must raise InputError."""
    equalised = fixture(
        None,
        None,
        "equalised",
        cases={
            "stmt_insert_single_autocommit@file": ([4_000_000, 5_000_000], [2_000_000, 2_500_000]),
            "mapper_query_all@1000@memory": ([3_000_000], [3_000_000]),
        },
    )
    defaults = fixture(
        None,
        None,
        "driver-defaults",
        cases={
            "mapper_query_all@1000@memory": ([3_000_000], [2_400_000]),
            "stmt_insert_single_autocommit@file": ([10_000_000], [12_500_000]),
        },
    )
    kwargs = dict(machine="test box", preset="clangcl-release-dual", commit="abc1234", date="2026-12-02")
    failures = []
    actual = render(equalised, defaults, causes=["stmt_insert_single_autocommit/file=PRAGMA synchronous"], **kwargs)
    if actual != SELF_TEST_EXPECTED:
        failures.append("rendered table differs from the expected text:\n" + actual)
    if any(line != line.rstrip() for line in actual.split("\n")):
        failures.append("rendered table has trailing whitespace")
    if "cause not given" not in render(equalised, defaults, **kwargs):
        failures.append("a marked row without --cause must read 'cause not given'")

    def must_fail(label, other, **extra):
        try:
            render(equalised, other, **kwargs, **extra)
        except InputError:
            return
        failures.append(f"{label}: expected an InputError")

    must_fail(
        "case set",
        fixture(None, None, "driver-defaults", cases={"mapper_query_all@1000@memory": ([3_000_000], [2_400_000])}),
    )
    def defaults_variant(**changes):
        samples = {k: ([v[2]], [v[3]]) for k, v in defaults[1].items()}
        return fixture(None, None, "driver-defaults", cases=samples, **changes)

    must_fail("rows", defaults_variant(rows=100))
    must_fail("runs", defaults_variant(runs=5))
    must_fail("warm-up", defaults_variant(warmup=0))
    must_fail("SQLite version", defaults_variant(versions=("3.45.1", "3.51.0")))
    must_fail("unknown cause", defaults, causes=["mapper_query_all@1000/memory=x"])
    self_test_marks(failures)
    self_test_header(failures, equalised, defaults, kwargs)
    self_test_read_result(failures)
    for failure in failures:
        print(f"self-test FAILED: {failure}", file=sys.stderr)
    return 0 if not failures else 1


def self_test_marks(failures):
    """A ratio above 1 is marked from its unrounded value, also in the equalised column."""
    for native, odbc, expected in (
        (1_003, 1_000, (f"1.003 {MARK}", True)),
        (1_000_001, 1_000_000, (f"1.001 {MARK}", True)),
        (1_000, 1_000, ("1.00", False)),
        (1_010, 1_000, (f"1.01 {MARK}", True)),
        (999, 1_000, ("1.00", False)),
    ):
        if ratio_text(native, odbc) != expected:
            failures.append(f"ratio {native}/{odbc}: expected {expected!r}, got {ratio_text(native, odbc)!r}")
    equalised = fixture(None, None, "equalised", cases={"c@file": ([1_000_000], [1_200_000])})
    defaults = fixture(None, None, "driver-defaults", cases={"c@file": ([1_000_000], [900_000])})
    text = render(equalised, defaults, causes=["c/file=because"])
    if f"| c | file | 1.000 | 1.200 | 1.20 {MARK} | 0.90 |" not in text or "`c/file` (equalised): cause: because" not in text:
        failures.append("a row marked in the equalised column must be marked and listed as such:\n" + text)


def self_test_header(failures, equalised, defaults, kwargs):
    """Without --commit there is no commit line; an accepted explicit synchronous level is printed."""
    text = render(equalised, defaults, **{**kwargs, "commit": None})
    if "Commit" in text:
        failures.append("without --commit the header must have no commit line")
    head, cases = equalised
    explicit = ({**head, "odbc_synchronous": "off", "native_synchronous": "off"}, cases)
    text = render(explicit, defaults, **kwargs)
    if "- Explicit synchronous level, equalised run, native: off" not in text:
        failures.append("an explicit synchronous level must be printed in the header")


def self_test_read_result(failures):
    """read_result parses the JSON, splits the key at its last '@', takes the minima, checks mode and levels."""

    def document(mode="equalised", native_sync=None, cases=None):
        return {
            "sqlite_version": {"odbc": "3.43.2", "native": "3.43.2"},
            "rows": 20000,
            "runs": 3,
            "warmup": 1,
            "settings": {"mode": mode, "odbc_synchronous": None, "native_synchronous": native_sync, "read_back": {}},
            "cases": cases or {"mapper_query_all@1000@memory": {"odbc_ns": [30, 10, 20], "native_ns": [7, 5, 6]}},
        }

    def read(doc, expected_mode):
        handle, path = tempfile.mkstemp(suffix=".json")
        try:
            with os.fdopen(handle, "w", encoding="utf-8") as f:
                json.dump(doc, f)
            return read_result(path, expected_mode)
        finally:
            os.remove(path)

    header, cases = read(document(), "equalised")
    if cases != {"mapper_query_all@1000@memory": ("mapper_query_all@1000", "memory", 10, 5)}:
        failures.append(f"read_result: unexpected cases {cases!r}")
    if (header["rows"], header["runs"], header["warmup"], header["odbc_version"]) != (20000, 3, 1, "3.43.2"):
        failures.append(f"read_result: unexpected header {header!r}")
    for label, doc, mode in (
        ("mode check", document(), "driver-defaults"),
        ("an explicit level in the driver-defaults column", document("driver-defaults", "normal"), "driver-defaults"),
        ("an explicit level other than off in the equalised column", document("equalised", "normal"), "equalised"),
        ("storage outside file|memory", document(cases={"c@disk": {"odbc_ns": [1], "native_ns": [1]}}), "equalised"),
        ("empty samples", document(cases={"c@file": {"odbc_ns": [], "native_ns": [1]}}), "equalised"),
    ):
        try:
            read(doc, mode)
            failures.append(f"read_result: {label}: expected an InputError")
        except InputError:
            pass
    try:
        read(document("equalised", "off"), "equalised")
    except InputError as e:
        failures.append(f"read_result: an explicit off in the equalised column must be accepted: {e}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--equalised", help="benchmark JSON of the run with the setup pragmas")
    parser.add_argument("--defaults", help="benchmark JSON of the --driver-defaults run")
    parser.add_argument("--machine", help="machine description for the header")
    parser.add_argument("--preset", help="build preset for the header (the JSON does not record it)")
    parser.add_argument(
        "--commit", help="commit of the measured build for the header (the JSON does not record it); omitted: no line"
    )
    parser.add_argument("--date", help="measurement date for the header (default: today)")
    parser.add_argument("--cause", action="append", default=[], help='"<case>/<storage>=<text>" for a marked row')
    parser.add_argument("--self-test", action="store_true", help="check the script against a built-in fixture")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.equalised or not args.defaults:
        parser.error("--equalised and --defaults are required")
    try:
        text = render(
            read_result(args.equalised, "equalised"),
            read_result(args.defaults, "driver-defaults"),
            machine=args.machine,
            preset=args.preset,
            commit=args.commit,
            date=args.date,
            causes=args.cause,
        )
    except InputError as e:
        print(f"error: {e}", file=sys.stderr)
        return 2
    out = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", newline="\n")
    out.write(text)
    out.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main())
