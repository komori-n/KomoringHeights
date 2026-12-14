#!/usr/bin/env python3
import contextlib
import io
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import check_file_lines as target


class CheckFileLinesTest(unittest.TestCase):
    def write(self, tmp: str, text: str) -> Path:
        path = Path(tmp) / "a.cpp"
        path.write_text(text, encoding="utf-8")
        return path

    def test_counts_lines_with_and_without_trailing_newline(self):
        self.assertEqual(target.count_lines(""), 0)
        self.assertEqual(target.count_lines("a\nb\n"), 2)
        self.assertEqual(target.count_lines("a\nb"), 2)

    def test_reports_only_files_over_the_limit(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = self.write(tmp, "x\n" * 4)
            self.assertEqual(target.find_violations([path], max_lines=4), [])
            self.assertEqual(target.find_violations([path], max_lines=3), [(path, 4)])

    def test_ignore_marker_skips_the_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = self.write(tmp, "// check-file-lines: ignore 理由\n" + "x\n" * 10)
            self.assertEqual(target.find_violations([path], max_lines=3), [])

    def test_ignore_marker_must_be_a_line_comment_near_the_top(self):
        for text in (
            'const char* s = "// check-file-lines: ignore";\n' + "x\n" * 10,
            "x\n" * 20 + "// check-file-lines: ignore 理由\n",
            "int a;  // check-file-lines: ignore 理由\n" + "x\n" * 10,
        ):
            with tempfile.TemporaryDirectory() as tmp:
                path = self.write(tmp, text)
                self.assertEqual(len(target.find_violations([path], max_lines=3)), 1)

    def test_warn_only_reports_but_succeeds(self):
        with tempfile.TemporaryDirectory() as tmp:
            over = self.write(tmp, "x\n" * (target.MAX_LINES + 1))
            with (
                patch.object(target, "target_paths", return_value=[over]),
                patch.object(target, "USER_ENGINE_DIR", Path(tmp).resolve()),
            ):
                for argv, expected in ((["x"], 1), (["x", "--warn-only"], 0)):
                    stderr = io.StringIO()
                    with contextlib.redirect_stderr(stderr):
                        self.assertEqual(target.main(argv), expected)
                    self.assertIn("行 (上限", stderr.getvalue())

    def test_target_paths_ignores_files_outside_srcs(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertEqual(target.target_paths([str(self.write(tmp, "x\n"))]), [])


if __name__ == "__main__":
    unittest.main()
