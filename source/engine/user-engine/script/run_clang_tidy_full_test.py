#!/usr/bin/env python3
import contextlib
import io
import tempfile
import unittest
from pathlib import Path

import run_clang_tidy_full as target


class OptionalBaselineTest(unittest.TestCase):
    def check(self, count: int, baseline: int) -> tuple[bool, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            exceeded = target.optional_exceeds_baseline(count, baseline)
        return exceeded, out.getvalue(), err.getvalue()

    def test_equal_is_silent_and_passes(self):
        self.assertEqual(self.check(75, 75), (False, "", ""))

    def test_increase_fails_with_guidance(self):
        exceeded, _, err = self.check(76, 75)
        self.assertTrue(exceeded)
        self.assertIn("lint-baseline.json", err)

    def test_decrease_passes_and_asks_to_lower_baseline(self):
        exceeded, out, err = self.check(70, 75)
        self.assertFalse(exceeded)
        self.assertIn("70", out)
        self.assertEqual(err, "")


class AffectedTranslationUnitsTest(unittest.TestCase):
    def test_changed_cpp_is_checked_by_itself(self):
        a, b = Path("a.cpp"), Path("b.cpp")
        self.assertEqual(target.affected_translation_units({a}, {a: set(), b: set()}), {a})

    def test_changed_header_selects_transitive_includers(self):
        h, mid, a, b, other = (Path(n) for n in ("h.hpp", "mid.hpp", "a.cpp", "b.cpp", "other.cpp"))
        includes = {a: {mid}, mid: {h}, b: {h}, other: set(), h: set()}
        self.assertEqual(target.affected_translation_units({h}, includes), {a, b})

    def test_unrelated_changes_do_not_pull_in_other_units(self):
        h, a, other = Path("h.hpp"), Path("a.cpp"), Path("other.cpp")
        self.assertEqual(target.affected_translation_units({h}, {a: {h}, other: set(), h: set()}), {a})

    def test_header_include_cycle_terminates(self):
        x, y, a = Path("x.hpp"), Path("y.hpp"), Path("a.cpp")
        self.assertEqual(target.affected_translation_units({x}, {x: {y}, y: {x}, a: {y}}), {a})


class DirectIncludesTest(unittest.TestCase):
    def test_resolves_quote_includes_against_includer_dir_and_srcs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "srcs/komori").mkdir(parents=True)
            local, shared, user = (
                root / "srcs/komori/local.hpp",
                root / "srcs/komori/shared.hpp",
                root / "srcs/komori/a.cpp",
            )
            local.write_text("")
            shared.write_text("")
            user.write_text(
                '#include <vector>\n#include "local.hpp"\n  #  include "komori/shared.hpp"\n#include "missing.hpp"\n'
            )
            original = target.USER_ENGINE
            target.USER_ENGINE = root
            try:
                self.assertEqual(target.direct_includes(user, {local, shared, user}), {local, shared})
            finally:
                target.USER_ENGINE = original


if __name__ == "__main__":
    unittest.main()
