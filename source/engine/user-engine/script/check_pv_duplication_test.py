#!/usr/bin/env python3
import contextlib
import io
import tempfile
import unittest
from pathlib import Path

import check_pv_duplication as target


class CheckPvDuplicationTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, rel, text):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def count(self, item):
        return target.count_item(item, self.root)

    def test_matches_counts_every_occurrence_and_skips_other_suffixes(self):
        self.write("a/x.hpp", "if (a <= b + 3 && c > d + 3) {}\nr = n + 3 * k;\n")
        self.write("a/x.txt", "b + 3\n")
        item = target.Item("k", "t", ("a/*",), "matches", pattern=r"\+ 3\b(?!\s*\*)", limit=1)
        count, locations = self.count(item)
        self.assertEqual(count, 2)
        self.assertEqual(locations, ["a/x.hpp:1"])

    def test_names_counts_distinct_names_once(self):
        self.write("x.cpp", "bool Foo(int);\nbool S::Foo(int) { return Bar(1) && Foo(2); }\n")
        item = target.Item("k", "t", ("*",), "names", names=("Foo", "Bar", "Baz"))
        count, locations = self.count(item)
        self.assertEqual(count, 2)
        self.assertEqual(locations, ["x.cpp:1 Foo", "x.cpp:2 Bar"])

    def test_functions_counts_enclosing_definitions_and_skips_excluded_and_definition_lines(self):
        self.write(
            "e.cpp",
            "void S::A(int x) {\n  core.Run(x);\n  core.Run(x);\n}\n"
            "void S::B() {\n  core.Run(0);\n}\n"
            "void S::Skip() {\n  core.Run(0);\n}\n"
            "bool Run(int x) {\n  return x;\n}\n",
        )
        item = target.Item(
            "k", "t", ("*.cpp",), "functions", pattern=r"(?<![\w:])Run\(|\.Run\(", exclude_functions=("Skip",)
        )
        count, locations = self.count(item)
        self.assertEqual(count, 2)
        self.assertEqual(locations, ["e.cpp:2 A", "e.cpp:6 B"])

    def test_identifiers_counts_distinct_spellings(self):
        self.write(
            "x.hpp", 'bool a_limit_hit; bool b_limit_hit_;\nif (a_limit_hit) {}\nos << "c_limit_hit=\\"" << 1;\n'
        )
        item = target.Item("k", "t", ("*",), "identifiers", pattern=r"\b\w*limit_hit\w*\b")
        self.assertEqual(self.count(item)[0], 2)

    def test_calls_per_name_reports_the_most_called_name_and_skips_definitions(self):
        self.write("x.cpp", "bool S::Foo(int) {\n  return Bar(1) && Foo(2);\n}\nvoid S::Run() { Bar(3); }\n")
        item = target.Item("k", "t", ("*.cpp",), "calls_per_name", names=("Foo", "Bar"))
        count, locations = self.count(item)
        self.assertEqual(count, 2)
        self.assertEqual(locations, ["x.cpp:2 Bar", "x.cpp:2 Foo", "x.cpp:4 Bar"])

    def test_main_fails_only_when_a_count_exceeds_its_limit(self):
        self.write("search/pv/x.hpp", "a <= b + 3;\n")
        original = target.ITEMS
        try:
            item = target.Item("k", "t", ("search/pv/**/*",), "matches", pattern=r"\+ 3\b", limit=1, goal="0")
            target.ITEMS = (item,)
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(target.main(["--root", str(self.root)]), 0)
            self.write("search/pv/y.hpp", "c > d + 3;\n")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(target.main(["--root", str(self.root)]), 1)
            self.assertIn("search/pv/y.hpp:1", out.getvalue())
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(target.main(["--root", str(self.root), "--warn-only"]), 0)
            self.assertIn("search/pv/y.hpp:1", out.getvalue())
        finally:
            target.ITEMS = original


if __name__ == "__main__":
    unittest.main()
