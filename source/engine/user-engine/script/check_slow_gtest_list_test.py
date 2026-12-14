#!/usr/bin/env python3
import tempfile
import unittest
from pathlib import Path

import check_slow_gtest_list as target

LISTING = """\
KomoringHeights.
  Heavy
  Light
Cases/ParamTest.
  Runs/Case1  # GetParam() = 1
"""


class CheckSlowGtestListTest(unittest.TestCase):
    def test_parses_suite_and_parameterized_names(self):
        self.assertEqual(
            target.parse_listed_tests(LISTING),
            ["KomoringHeights.Heavy", "KomoringHeights.Light", "Cases/ParamTest.Runs/Case1"],
        )

    def test_reads_patterns_without_comments_or_blank_lines(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "slow.txt"
            path.write_text("# comment\n\nKomoringHeights.Heavy\n", encoding="utf-8")
            self.assertEqual(target.read_patterns(path), ["KomoringHeights.Heavy"])

    def test_detects_only_patterns_matching_no_test(self):
        tests = target.parse_listed_tests(LISTING)
        patterns = ["KomoringHeights.Heavy", "KomoringHeights.Renamed", "Cases/ParamTest.*"]
        self.assertEqual(target.find_stale_patterns(patterns, tests), ["KomoringHeights.Renamed"])


if __name__ == "__main__":
    unittest.main()
