#!/usr/bin/env python3
import unittest

import check_gtest_name_length as target


class FindLongNamesTest(unittest.TestCase):
    def test_boundary(self):
        ok = "A" * 60
        ng = "B" * 61
        text = f"TEST(S, {ok}) {{}}\nTEST_F(S, {ng}) {{\n}}\n"
        self.assertEqual(target.find_long_names(text), [f"S.{ng}"])

    def test_param_and_indent(self):
        ng = "C" * 61
        self.assertEqual(target.find_long_names(f"  TEST_P(P,{ng}) {{}}"), [f"P.{ng}"])

    def test_compare(self):
        self.assertEqual(target.compare(["a", "b"], ["b", "c"]), (["a"], ["c"]))


if __name__ == "__main__":
    unittest.main()
