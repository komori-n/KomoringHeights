#!/usr/bin/env python3
import unittest

import check_include_layers as target

RULES = """
unit common :
unit shogi : common
except shogi/a.hpp -> komori/common/x.hpp : テスト
"""


class CheckIncludeLayersTest(unittest.TestCase):
    def setUp(self):
        self.units, self.exceptions = target.parse_rules(RULES)

    def check(self, rel, text):
        return target.check_file(rel, text, self.units, self.exceptions)

    def test_allowed_and_same_unit_includes_pass(self):
        self.assertEqual(
            self.check("shogi/a.hpp", '#include "komori/common/y.hpp"\n#include "komori/shogi/b.hpp"\n'), []
        )

    def test_disallowed_direction_is_reported_with_line(self):
        problems = self.check("common/a.hpp", '#include <vector>\n#include "komori/shogi/b.hpp"\n')
        self.assertEqual(len(problems), 1)
        self.assertIn("common/a.hpp:2", problems[0])

    def test_exception_allows_only_the_listed_pair(self):
        self.assertEqual(self.check("common/a.hpp", '#include "komori/shogi/b.hpp"\n')[0][:13], "common/a.hpp:")
        rules = RULES + "except common/a.hpp -> komori/shogi/b.hpp : テスト\n"
        units, exceptions = target.parse_rules(rules)
        self.assertEqual(target.check_file("common/a.hpp", '#include "komori/shogi/b.hpp"\n', units, exceptions), [])
        self.assertEqual(
            len(target.check_file("common/a.hpp", '#include "komori/shogi/c.hpp"\n', units, exceptions)), 1
        )

    def test_external_includes_are_ignored(self):
        self.assertEqual(self.check("common/a.hpp", '#include "search.h"\n#include <position.h>\n'), [])

    def test_unknown_allowed_unit_is_rejected(self):
        with self.assertRaises(ValueError):
            target.parse_rules("unit a : b\n")

    def test_current_tree_has_no_violation(self):
        self.assertEqual(target.main([]), 0)


if __name__ == "__main__":
    unittest.main()
