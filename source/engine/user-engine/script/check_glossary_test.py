import unittest

import check_glossary as cg

GLOSSARY = """# x
### 確定済みの完全一致リスト
| 禁止表記（完全一致） | 置き換え先の正式表記 | 補足と除外条件 |
| --- | --- | --- |
| `攻め方` | `攻方` | 表記揺れ |
| `証明数` | `pn` | 初出説明「証明数（`pn`）」を除く |
| `保護世代` | `PV保護世代` | 一部を除く |
| `old_name` | `new_name` | 改名の完了後に有効化する |
## 別節
| `玉方` | `x` | y |
"""


class ParseRulesTest(unittest.TestCase):
    def test_reads_only_active_rows_of_the_section(self):
        rules = cg.parse_rules(GLOSSARY)
        self.assertEqual([r.banned for r in rules], ["攻め方", "証明数", "保護世代"])
        self.assertEqual(rules[1].exempt, ["証明数（`pn`）"])

    def test_real_glossary_parses(self):
        text = (cg.REPO_ROOT / cg.GLOSSARY).read_text()
        self.assertGreater(len(cg.parse_rules(text)), 20)


class LineTest(unittest.TestCase):
    def setUp(self):
        self.rules = cg.parse_rules(GLOSSARY)

    def hits(self, line, is_cpp=False):
        return [r.banned for r in cg.violations_in_line(cg.prose_of(line, is_cpp), self.rules)]

    def test_flags_variant(self):
        self.assertEqual(self.hits("攻め方が指す"), ["攻め方"])

    def test_ignores_inline_code(self):
        self.assertEqual(self.hits("`攻め方` は使わない"), [])

    def test_first_use_exemption(self):
        self.assertEqual(self.hits("証明数（`pn`）を使う"), [])
        self.assertEqual(self.hits("証明数を使う"), ["証明数"])

    def test_official_containing_banned_is_not_flagged(self):
        self.assertEqual(self.hits("PV保護世代を進める"), [])
        self.assertEqual(self.hits("保護世代を進める"), ["保護世代"])

    def test_cpp_only_comments(self):
        self.assertEqual(self.hits('auto s = "攻め方";', True), [])
        self.assertEqual(self.hits("int x;  // 攻め方", True), ["攻め方"])


class DiffTest(unittest.TestCase):
    def test_only_added_lines_are_checked(self):
        diff = "+++ b/a.md\n@@ -1,2 +1,3 @@\n+攻め方\n@@ -9,0 +11,1 @@\n+ok\n"
        added = cg.parse_added(diff)
        self.assertEqual(added["a.md"], [1, 11])
        content = "攻め方\n古い攻め方\n\n\n\n\n\n\n\n\nok\n"
        problems = cg.check(cg.parse_rules(GLOSSARY), {"a.md": [11]}, lambda _p: content)
        self.assertEqual(problems, [])
        problems = cg.check(cg.parse_rules(GLOSSARY), {"a.md": [1]}, lambda _p: content)
        self.assertEqual(len(problems), 1)
        self.assertIn("攻方", problems[0])

    def test_fenced_lines_skipped(self):
        content = "```\n攻め方\n```\n"
        self.assertEqual(cg.check(cg.parse_rules(GLOSSARY), {"a.md": [2]}, lambda _p: content), [])

    def test_glossary_itself_skipped(self):
        problems = cg.check(cg.parse_rules(GLOSSARY), {str(cg.GLOSSARY): [1]}, lambda _p: "攻め方\n")
        self.assertEqual(problems, [])


if __name__ == "__main__":
    unittest.main()
