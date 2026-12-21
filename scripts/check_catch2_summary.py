#!/usr/bin/env python3
"""Decide whether both Muyo test binaries reported a passing Catch2 suite.

The CI Sanitize job runs ``tests`` and ``rg_tests`` with LeakSanitizer enabled and, when the suite
exited 1 only because of leaks, asks whether every leak came from outside this repository. It may
only treat the run as "the tests passed, the leaks are external" when both binaries actually passed
(#189). This helper answers that suite-level question.

Catch2 prints one summary per binary, in two forms:

* ``All tests passed (N assertions in M test cases)`` when no case is skipped;
* ``test cases: N | X passed | Y skipped`` (and an ``assertions:`` line) when cases are skipped.

It does not print ``All tests passed`` when any case is skipped, so grepping for that line alone
treats a skipped suite as failed (#431). A failing run prints ``failed`` in its ``test cases:`` or
``assertions:`` summary, which must never be accepted even when the other binary passed.

Usage
-----
  check_catch2_summary.py --file tests.out
  check_catch2_summary.py --self-test

Exit status: 0 when both binaries reported a passing summary and no summary reported a failure, 1
otherwise, 2 on a usage or input error. The CI Sanitize job uses exit 0 to reach
``scripts/check_sanitizer_report.py`` and exit 1 to keep the failed run failed.
"""

from __future__ import annotations

import argparse
import re
import sys

# One summary line per binary. Catch2 singularises the counts ("1 assertion in 1 test case").
ALL_TESTS_PASSED = re.compile(r"^All tests passed \([0-9]+ assertion(?:s)? in [0-9]+ test case(?:s)?\)$")
SKIPPED_CASES_PASSED = re.compile(r"^test cases: +[0-9]+ \| +[0-9]+ passed \| +[0-9]+ skipped$")
# A failing suite prints how many cases or assertions failed; neither form is a passing summary.
FAILED_SUMMARY = re.compile(r"^(?:test cases|assertions): .*\bfailed\b")


def evaluate(text: str) -> tuple[bool, int, int]:
    """Return (passed, passing_summaries, failed_summaries) for Catch2 output text."""
    passing = 0
    failed = 0
    for line in text.splitlines():
        if ALL_TESTS_PASSED.match(line) or SKIPPED_CASES_PASSED.match(line):
            passing += 1
        elif FAILED_SUMMARY.match(line):
            failed += 1
    return (passing >= 2 and failed == 0), passing, failed


def scan(path: str) -> int:
    """Print the suite verdict for one captured ``tests.out`` and return the exit status."""
    with open(path, encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    passed, passing, failed = evaluate(text)
    print(f"suite summary: {passing} passing summary line(s), {failed} failed summary line(s)")
    if passed:
        print("suite summary: both binaries reported a passing Catch2 suite")
        return 0
    print(
        "suite summary: not both binaries passing (expected two passing summaries, "
        "either 'All tests passed' or a skipped-cases summary, and no failed summary)"
    )
    return 1


SELF_TEST_CASES: list[tuple[str, str, bool]] = [
    (
        "tests all passed, rg_tests skipped",
        "All tests passed (2213 assertions in 159 test cases)\n"
        "test cases:  133 |  130 passed | 3 skipped\n"
        "assertions: 3374 | 3374 passed | 0 skipped\n",
        True,
    ),
    (
        "both binaries skipped cases",
        "test cases:  10 |  8 passed | 2 skipped\n"
        "assertions: 100 | 100 passed | 0 skipped\n"
        "test cases:  133 |  124 passed | 9 skipped\n"
        "assertions: 2925 | 2925 passed | 0 skipped\n",
        True,
    ),
    (
        "singular Catch2 counts with a skipped case",
        "All tests passed (1 assertion in 1 test case)\n"
        "test cases: 1 | 0 passed | 1 skipped\n",
        True,
    ),
    (
        "one binary has no summary",
        "All tests passed (10 assertions in 2 test cases)\n",
        False,
    ),
    (
        "rg_tests reported a failed case",
        "All tests passed (10 assertions in 2 test cases)\n"
        "test cases:  5 |  4 passed | 1 failed | 2 skipped\n"
        "assertions: 20 | 18 passed | 1 failed | 1 skipped\n",
        False,
    ),
    (
        "passing case summary but failed assertion summary",
        "test cases:  5 |  5 passed | 0 skipped\n"
        "assertions: 20 | 19 passed | 1 failed\n"
        "All tests passed (10 assertions in 2 test cases)\n",
        False,
    ),
    (
        "both binaries without skips",
        "All tests passed (10 assertions in 2 test cases)\n"
        "All tests passed (20 assertions in 4 test cases)\n",
        True,
    ),
    (
        "no summaries at all",
        "Randomness seeded to: 1\n",
        False,
    ),
]


def self_test() -> int:
    """Prove the classifier accepts both passing forms and rejects failures and missing summaries."""
    failures = 0
    for name, text, expected in SELF_TEST_CASES:
        passed, passing, failed = evaluate(text)
        if passed != expected:
            print(f"SELF-TEST FAIL: {name}: expected passed={expected}, got {passed} ({passing} passing, {failed} failed)")
            failures += 1
    if failures:
        print(f"check_catch2_summary: {failures} self-test case(s) failed")
        return 1
    print(f"check_catch2_summary: self-test OK ({len(SELF_TEST_CASES)} cases)")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--file", help="captured stdout/stderr of both test binaries (tests.out)")
    group.add_argument("--self-test", action="store_true", help="run the built-in classifier cases")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    try:
        return scan(args.file)
    except OSError as error:
        print(f"check_catch2_summary: cannot read {args.file!r}: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
