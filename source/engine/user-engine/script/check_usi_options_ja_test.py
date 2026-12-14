import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import check_usi_options_ja as ja
import normal_engine

REPO_ROOT = normal_engine.REPO_ROOT
BUILD_SCRIPTS = [REPO_ROOT / "script" / "build.sh", REPO_ROOT / "script" / "msys2_build.sh"]


class ParseJaFileTest(unittest.TestCase):
    def test_parses_keys_and_ignores_comments(self):
        table, problems = ja.parse_ja_file("# c\n\nA  あ\nB\tい\n".encode())
        self.assertEqual(table, {"A": "あ", "B": "い"})
        self.assertEqual(problems, [])

    def test_rejects_bom_cr_space_and_duplicate(self):
        _, problems = ja.parse_ja_file(b"\xef\xbb\xbfA a\r\n")
        self.assertEqual(len(problems), 2)
        _, problems = ja.parse_ja_file("A あ い\n".encode())
        self.assertEqual(len(problems), 1)
        _, problems = ja.parse_ja_file("A あ\nA い\n".encode())
        self.assertEqual(len(problems), 1)

    def test_rejects_shift_jis(self):
        _, problems = ja.parse_ja_file("A あ\n".encode("cp932"))
        self.assertEqual(len(problems), 1)

    def test_engine_keys_include_combo_vars(self):
        keys = ja.engine_keys(
            "id name x\n"
            "option name Hash type spin default 1 min 1 max 2\n"
            "option name Mode type combo default A var A var B\n"
            "usiok\n"
        )
        self.assertEqual(keys, {"Hash", "Mode", "A", "B"})

    def test_check_reports_missing_and_stale_keys(self):
        problems = ja.check({"A", "B"}, "A あ\nC う\n".encode())
        self.assertEqual(sorted(problems), ["エンジンに無いキー: C", "訳が無い: B"])


class JaFileMatchesEngineTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        reason = normal_engine.problem()
        if reason is None:
            return
        if normal_engine.allow_missing():
            raise unittest.SkipTest(f"{normal_engine.ALLOW_ENV}=1: {reason}")
        raise AssertionError(reason)

    def test_keys_match_usi_output(self):
        keys = ja.engine_keys(ja.read_usi_output(normal_engine.engine_path()))
        self.assertGreater(len(keys), 15)
        self.assertEqual(ja.check(keys, ja.DEFAULT_JA_FILE.read_bytes()), [])

    def test_renamed_key_in_ja_file_copy_fails_check(self):
        keys = ja.engine_keys(ja.read_usi_output(normal_engine.engine_path()))
        data = ja.DEFAULT_JA_FILE.read_text(encoding="utf-8")
        victim = next(line.split()[0] for line in data.splitlines() if line and not line.startswith("#"))
        with tempfile.TemporaryDirectory() as folder:
            copy = Path(folder) / "usi_options_ja.txt"
            copy.write_text(data.replace(f"{victim} ", f"{victim}_renamed ", 1), encoding="utf-8")
            result = subprocess.run(
                [
                    sys.executable,
                    str(Path(ja.__file__)),
                    "--engine",
                    str(normal_engine.engine_path()),
                    "--ja-file",
                    str(copy),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(result.returncode, 1)
        self.assertIn(f"訳が無い: {victim}", result.stderr)
        self.assertIn(f"エンジンに無いキー: {victim}_renamed", result.stderr)
        self.assertIn(victim, keys)


class BuildScriptsShipJaFileTest(unittest.TestCase):
    def test_build_scripts_copy_ja_file_next_to_binary(self):
        for script in BUILD_SCRIPTS:
            text = script.read_text(encoding="utf-8")
            self.assertRegex(
                text,
                re.escape("cp engine/user-engine/docs/usi_options_ja.txt ${BUILDDIR}/${TGSTR}_ja.txt"),
                str(Path(script).name),
            )


if __name__ == "__main__":
    unittest.main()
