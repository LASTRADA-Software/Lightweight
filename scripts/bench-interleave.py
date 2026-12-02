#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run two builds of LightweightBindFetchBenchmark alternately and compare their per-case minima.

    bench-interleave.py --base DIR|EXE --new DIR|EXE [--rounds 15] [--rows 20000] [--runs 2]
                        [--setup-sql SQL]... [--connection STR] [--tolerance-percent 2] [--json OUT]
    bench-interleave.py --self-test

Comparing two result files recorded one after the other cannot resolve a few percent on a machine whose
load drifts: two runs of the same binary differ by more than that. This script runs the base and the new
binary alternately in the same time window instead (base first in even rounds, new first in odd ones),
each invocation with --warmup 1, and compares the MINIMUM of all runs per case: the minimum is the run
least disturbed by the rest of the machine, and both sides get the same chances to hit a quiet moment.

A case regresses when min(new) > min(base) * (1 + tolerance / 100). Cases only the new binary has are
listed as "new case, not compared"; a case only the base binary has is an input error.

For a SQLite connection string, each side gets its own database file (`Database=bench-base.db` /
`bench-new.db` in a temporary directory is appended), so neither side runs on the other's file. Other
connection strings are used as given; the invocations run one after another, never in parallel.

Exit codes: 0 every compared case ok, 1 at least one regression, 2 usage or input error.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

BENCHMARK_NAME = "LightweightBindFetchBenchmark"
SIDES = ("base", "new")


class InputError(Exception):
    """The benchmark cannot be run or its output cannot be compared (exit code 2)."""


def is_number(value):
    """True for an int or float run time; bool is an int in Python but never a time."""
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def resolve_executable(path_text, label):
    """The benchmark executable: @p path_text itself, or the benchmark inside the directory it names."""
    path = Path(path_text)
    if path.is_dir():
        candidates = [path / (BENCHMARK_NAME + ".exe"), path / BENCHMARK_NAME]
        path = next((c for c in candidates if c.is_file()), candidates[0])
    if not path.is_file():
        raise InputError(f"--{label}: no benchmark executable at {path}")
    return path.resolve()


def is_sqlite(connection):
    return "sqlite" in connection.lower()


def side_connection(connection, side, work_dir):
    """The connection string for one side: its own database file for SQLite, as given otherwise."""
    if not is_sqlite(connection):
        return connection
    if "database=" in connection.lower().replace(" ", ""):
        raise InputError("--connection: for SQLite pass the driver only; the database file is chosen per side")
    return f"{connection.rstrip(';')};Database={Path(work_dir) / f'bench-{side}.db'}"


def read_runs(path):
    """{case: [run_ns, ...]} from one benchmark JSON file."""
    try:
        with open(path, encoding="utf-8") as f:
            cases = json.load(f)["cases"]
        runs = {name: case["runs_ns"] for name, case in cases.items()}
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
        raise InputError(f"cannot read benchmark output {path}: {type(e).__name__}: {e}") from e
    for name, values in runs.items():
        if not isinstance(values, list) or not values or not all(is_number(v) for v in values):
            raise InputError(f"benchmark output {path}: case {name}: runs_ns must be a non-empty list of numbers")
    return runs


def run_once(exe, connection, args, json_path, work_dir, runner=subprocess.run):
    """Runs the benchmark once and returns its runs per case.

    The JSON file is deleted first, so that a run which exits 0 without writing it cannot hand back the
    previous round's samples; a file still missing after the run is an input error.
    @param runner Runs the command; subprocess.run, or a stand-in for the self-test.
    """
    json_path = Path(json_path)
    try:
        json_path.unlink(missing_ok=True)
    except OSError as e:
        raise InputError(f"cannot delete the previous benchmark output {json_path}: {type(e).__name__}: {e}") from e
    command = [str(exe), "--warmup", "1", "--runs", str(args.runs), "--rows", str(args.rows), "--json", str(json_path)]
    for sql in args.setup_sql:
        command += ["--setup-sql", sql]
    command.append(connection)
    # The executable's own directory first on PATH, so it loads the DLLs next to it, not another build's.
    env = dict(os.environ, PATH=str(exe.parent) + os.pathsep + os.environ.get("PATH", ""))
    result = runner(command, cwd=work_dir, env=env, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        tail = (result.stderr or result.stdout).strip().splitlines()[-3:]
        raise InputError(f"{exe} exited with {result.returncode}: {' | '.join(tail)}")
    if not json_path.exists():
        raise InputError(f"{exe} exited with 0 but did not write {json_path}")
    return read_runs(json_path)


def compare(base, new, tolerance):
    """Per-case verdicts from the collected runs.

    @param base {case: [run_ns, ...]} of the base binary.
    @param new {case: [run_ns, ...]} of the new binary.
    @return [(case, base_min or None, new_min, delta_percent or None, verdict)] sorted by case name.
    @raise InputError when the base has a case the new binary lacks, or a base minimum is not positive.
    """
    missing = sorted(set(base) - set(new))
    if missing:
        raise InputError(f"cases missing from --new: {', '.join(missing)}")
    rows = []
    for name in sorted(new):
        new_min = min(new[name])
        if name not in base:
            rows.append((name, None, new_min, None, "new case, not compared"))
            continue
        base_min = min(base[name])
        if base_min <= 0:
            raise InputError(f"base case {name} has a minimum of {base_min} ns; cannot compare against it")
        delta = (new_min - base_min) / base_min * 100.0
        verdict = "regression" if new_min > base_min * (1 + tolerance / 100.0) else "ok"
        rows.append((name, base_min, new_min, delta, verdict))
    return rows


def print_table(rows):
    print(f"{'case':<40} {'base min ms':>12} {'new min ms':>12} {'delta %':>8}  verdict")
    for name, base_min, new_min, delta, verdict in rows:
        base_text = f"{base_min / 1e6:>12.3f}" if base_min is not None else f"{'-':>12}"
        delta_text = f"{delta:>+8.2f}" if delta is not None else f"{'-':>8}"
        print(f"{name:<40} {base_text} {new_min / 1e6:>12.3f} {delta_text}  {verdict}")


def self_test():
    def verdicts(base, new, tolerance=2.0):
        return {name: verdict for name, _, _, _, verdict in compare(base, new, tolerance)}

    # The minimum decides, not the median: a noisy run on either side does not matter.
    assert verdicts({"a": [100, 150, 300]}, {"a": [101, 400, 900]}) == {"a": "ok"}  # +1 %
    assert verdicts({"a": [100, 101]}, {"a": [103, 103]}) == {"a": "regression"}  # +3 %
    assert verdicts({"a": [100]}, {"a": [102]}) == {"a": "ok"}  # exactly at the tolerance
    assert verdicts({"a": [100]}, {"a": [103]}, tolerance=5.0) == {"a": "ok"}  # wider tolerance
    assert verdicts({"a": [100]}, {"a": [80]}) == {"a": "ok"}  # faster
    assert verdicts({"a": [100], "b": [10]}, {"a": [100], "b": [11]}) == {"a": "ok", "b": "regression"}

    rows = compare({"a": [100]}, {"a": [100], "z": [5]}, 2.0)  # a case only the new binary has
    assert rows[1] == ("z", None, 5, None, "new case, not compared")
    assert rows[0][3] == 0.0

    def refuses(base, new):
        try:
            compare(base, new, 2.0)
        except InputError:
            return True
        return False

    assert refuses({"a": [1], "b": [1]}, {"a": [1]})  # a case only the base binary has
    assert refuses({"a": [0]}, {"a": [1]})  # zero base minimum
    assert not refuses({"a": [1]}, {"a": [0]})  # zero is fine on the new side

    assert side_connection("DRIVER=SQLite3", "base", "w") == f"DRIVER=SQLite3;Database={Path('w') / 'bench-base.db'}"
    assert side_connection("DRIVER={PostgreSQL Unicode};Server=x", "new", "w") == "DRIVER={PostgreSQL Unicode};Server=x"
    try:
        side_connection("DRIVER=SQLite3;Database=x.db", "base", "w")
        raise AssertionError("a SQLite template naming a database must be refused")
    except InputError:
        pass

    # run_once deletes the previous round's JSON first: a run that exits 0 without writing it is an error,
    # never the old samples again.
    with tempfile.TemporaryDirectory() as scratch:
        json_path = Path(scratch) / "base.json"
        run_args = argparse.Namespace(runs=1, rows=1, setup_sql=[])

        def writing_runner(command, **_):
            Path(command[command.index("--json") + 1]).write_text('{"cases": {"a": {"runs_ns": [7]}}}', "utf-8")
            return subprocess.CompletedProcess(command, 0, "", "")

        def silent_runner(command, **_):
            return subprocess.CompletedProcess(command, 0, "", "")

        exe = Path(scratch) / "bench"
        assert run_once(exe, "DRIVER=SQLite3", run_args, json_path, scratch, writing_runner) == {"a": [7]}
        assert json_path.exists()  # the stale file a silent run must not reuse
        try:
            run_once(exe, "DRIVER=SQLite3", run_args, json_path, scratch, silent_runner)
            raise AssertionError("a run that leaves no JSON file must be refused")
        except InputError:
            pass
        assert not json_path.exists()

        # A previous output that cannot be deleted (here: a directory in its place) is an input error, not a
        # traceback.
        blocked_path = Path(scratch) / "blocked.json"
        blocked_path.mkdir()
        try:
            run_once(exe, "DRIVER=SQLite3", run_args, blocked_path, scratch, writing_runner)
            raise AssertionError("an undeletable previous output must be refused")
        except InputError:
            pass
    print("self-test ok")
    return 0


def positive_int(text):
    value = int(text)
    if value < 1:
        raise argparse.ArgumentTypeError(f"must be at least 1, got {value}")
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--base", help="baseline build: the benchmark executable or the directory holding it")
    parser.add_argument("--new", help="build under test: the benchmark executable or the directory holding it")
    parser.add_argument("--rounds", type=positive_int, default=15, help="alternating rounds (default 15)")
    parser.add_argument("--rows", type=positive_int, default=20000, help="rows per run (default 20000)")
    parser.add_argument("--runs", type=positive_int, default=2, help="timed runs per invocation (default 2)")
    parser.add_argument("--setup-sql", action="append", default=[], help="passed through to the benchmark")
    parser.add_argument("--connection", default="DRIVER=SQLite3", help="connection string (default DRIVER=SQLite3)")
    parser.add_argument("--tolerance-percent", type=float, default=2.0)
    parser.add_argument("--json", dest="json_out", help="write every run and the verdicts to this file")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()

    if args.self_test:
        return self_test()
    if not args.base or not args.new:
        parser.error("--base and --new are required")
    if args.tolerance_percent < 0:
        parser.error("--tolerance-percent must not be negative")

    work_dir = tempfile.mkdtemp(prefix="bench-interleave-")
    try:
        exes = {"base": resolve_executable(args.base, "base"), "new": resolve_executable(args.new, "new")}
        connections = {side: side_connection(args.connection, side, work_dir) for side in SIDES}
        collected = {side: {} for side in SIDES}
        for round_index in range(args.rounds):
            order = SIDES if round_index % 2 == 0 else tuple(reversed(SIDES))
            print(f"round {round_index + 1}/{args.rounds}: {' then '.join(order)}", file=sys.stderr, flush=True)
            for side in order:
                json_path = Path(work_dir) / f"{side}.json"
                for name, runs in run_once(exes[side], connections[side], args, json_path, work_dir).items():
                    collected[side].setdefault(name, []).extend(runs)
        rows = compare(collected["base"], collected["new"], args.tolerance_percent)
    except InputError as e:
        print(f"error: {e}", file=sys.stderr)
        return 2
    finally:
        shutil.rmtree(work_dir, ignore_errors=True)

    print(f"{args.rounds} rounds x {args.runs} runs x {args.rows} rows per side, tolerance {args.tolerance_percent} %")
    print_table(rows)
    if args.json_out:
        report = {
            "rounds": args.rounds,
            "runs": args.runs,
            "rows": args.rows,
            "tolerance_percent": args.tolerance_percent,
            "cases": {
                name: {
                    "base_runs_ns": collected["base"].get(name, []),
                    "new_runs_ns": collected["new"][name],
                    "verdict": verdict,
                }
                for name, _, _, _, verdict in rows
            },
        }
        try:
            with open(args.json_out, "w", encoding="utf-8") as f:
                json.dump(report, f, indent=1)
        except OSError as e:
            print(f"error: cannot write {args.json_out}: {e}", file=sys.stderr)
            return 2
    return 1 if any(verdict == "regression" for *_, verdict in rows) else 0


if __name__ == "__main__":
    sys.exit(main())
