#!/usr/bin/env python3
import subprocess
import tempfile
import unittest
from pathlib import Path

import check_commit_msg as target

SCRIPT = Path(target.__file__).resolve()


class SubjectAsciiTest(unittest.TestCase):
    def test_rejects_japanese_subject(self):
        self.assertTrue(target.check_subject_ascii("chore: clang-tidyへ性能系8チェックを追加し指摘を修正\n"))

    def test_accepts_english_subject_with_japanese_body(self):
        self.assertEqual(target.check_subject_ascii("fix: handle empty input\n\n本文は日本語でもよい\n"), [])

    def test_ignores_comment_lines(self):
        self.assertEqual(target.check_subject_ascii("# コメント\nfix: x\n"), [])


class CliTest(unittest.TestCase):
    def run_check(self, cwd, *args):
        return subprocess.run(["python3", "-I", str(SCRIPT), *args], cwd=cwd, capture_output=True, text=True)

    def test_subject_ascii_cli(self):
        with tempfile.TemporaryDirectory() as tmp:
            msg = Path(tmp, "msg")
            msg.write_text("chore: 日本語の件名\n", encoding="utf-8")
            self.assertEqual(self.run_check(tmp, "subject-ascii", str(msg)).returncode, 1)
            msg.write_text("chore: english subject\n", encoding="utf-8")
            self.assertEqual(self.run_check(tmp, "subject-ascii", str(msg)).returncode, 0)


if __name__ == "__main__":
    unittest.main()
