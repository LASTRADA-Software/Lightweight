#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare two LightweightBindFetchBenchmark JSON files.

    bench-compare.py BASE.json NEW.json [--self BASE2.json] [--tolerance-percent 2]
    bench-compare.py --self-test

Allowed slowdown per case = max(tolerance, self_spread), where self_spread is the relative difference
between the medians of two runs of the *same* baseline build (0 without --self).

Exit codes: 0 every case ok, 1 at least one regression, 2 unusable input.
"""

import argparse
import json
import statistics
import sys

MIN_RUNS = 10


class InputError(Exception):
    """The input files cannot be compared (exit code 2)."""


def median(values):
    return statistics.median(values)


def allowed_percent(base, self_runs, tol):
    """Allowed slowdown in percent: the tolerance, widened by the baseline's own run-to-run spread."""
    base_median = median(base)
    spread = abs(median(self_runs) - base_median) / base_median * 100.0 if self_runs else 0.0
    return max(tol, spread)


def verdict(base, new, self_runs, tol):
    """Returns "ok" or "regression" for one case."""
    base_median = median(base)
    slowdown = (median(new) - base_median) / base_median * 100.0
    return "ok" if slowdown <= allowed_percent(base, self_runs, tol) else "regression"


def load(path):
    try:
        with open(path, encoding="utf-8") as f:
            return {name: case["runs_ns"] for name, case in json.load(f)["cases"].items()}
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
        raise InputError(f"cannot read benchmark file {path}: {type(e).__name__}: {e}") from e


def is_number(value):
    """True for an int or float run time; bool is an int in Python but never a time."""
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def validate(files):
    """files: list of (label, {case: runs}), the baseline first. Raises InputError on differing case sets,
    too few runs, non-numeric run times, or a baseline median of zero (every delta is relative to it)."""
    first_label, first = files[0]
    for label, data in files[1:]:
        if set(data) != set(first):
            raise InputError(f"{label} and {first_label} do not contain the same set of cases")
    for label, data in files:
        for name, runs in data.items():
            if not isinstance(runs, list) or not all(is_number(r) for r in runs):
                raise InputError(f"{label} case {name}: runs_ns must be a list of numbers")
            if len(runs) < MIN_RUNS:
                raise InputError(f"{label} case {name} has {len(runs)} runs, need at least {MIN_RUNS}")
    for name, runs in first.items():
        if median(runs) <= 0:
            raise InputError(f"{first_label} case {name} has a median of {median(runs)} ns; cannot compare against it")


def self_test():
    assert verdict(base=[100] * 10, new=[101] * 10, self_runs=None, tol=2.0) == "ok"  # +1 %
    assert verdict(base=[100] * 10, new=[103] * 10, self_runs=None, tol=2.0) == "regression"  # +3 %
    assert verdict(base=[100] * 10, new=[103] * 10, self_runs=[104] * 10, tol=2.0) == "ok"  # spread 4 %
    assert verdict(base=[100] * 10, new=[90] * 10, self_runs=None, tol=2.0) == "ok"  # faster

    def refuses(files):
        try:
            validate(files)
        except InputError:
            return True
        return False

    full = {"a": [1] * 10, "b": [1] * 10}
    assert not refuses([("base", full), ("new", dict(full))])
    assert refuses([("base", full), ("new", {"a": [1] * 10, "b": [1] * 9})])  # fewer than 10 runs
    assert refuses([("base", full), ("new", {"a": [1] * 10})])  # differing case sets
    assert refuses([("base", full), ("new", {"a": [1] * 10, "c": [1] * 10})])  # same size, different names
    assert refuses([("base", full), ("new", {"a": [1] * 9 + ["x"], "b": [1] * 10})])  # non-numeric run
    assert refuses([("base", full), ("new", {"a": [1] * 9 + [None], "b": [1] * 10})])  # null run
    assert refuses([("base", full), ("new", {"a": "1" * 10, "b": [1] * 10})])  # runs_ns not a list
    assert refuses([("base", {"a": [0] * 10, "b": [1] * 10}), ("new", full)])  # zero baseline median
    assert not refuses([("base", full), ("new", {"a": [0] * 10, "b": [1] * 10})])  # zero is fine on the new side
    print("self-test ok")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("base", nargs="?")
    parser.add_argument("new", nargs="?")
    parser.add_argument("--self", dest="self_file", help="second run of the baseline build, to measure run-to-run spread")
    parser.add_argument("--tolerance-percent", type=float, default=2.0)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()

    if args.self_test:
        return self_test()
    if not args.base or not args.new:
        parser.error("BASE.json and NEW.json are required")

    try:
        files = [("base", load(args.base)), ("new", load(args.new))]
        if args.self_file:
            files.append(("self", load(args.self_file)))
        validate(files)
    except InputError as e:
        print(f"error: {e}", file=sys.stderr)
        return 2
    base, new = files[0][1], files[1][1]
    self_runs = files[2][1] if args.self_file else None

    failed = False
    print(f"{'case':<40} {'base ms':>10} {'new ms':>10} {'delta %':>8} {'allowed %':>9}  verdict")
    for name in sorted(base):
        bm, nm = median(base[name]), median(new[name])
        case_self = self_runs[name] if self_runs else None
        allowed = allowed_percent(base[name], case_self, args.tolerance_percent)
        v = verdict(base[name], new[name], case_self, args.tolerance_percent)
        failed |= v != "ok"
        print(f"{name:<40} {bm / 1e6:>10.3f} {nm / 1e6:>10.3f} {(nm - bm) / bm * 100:>+8.2f} {allowed:>9.2f}  {v}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
