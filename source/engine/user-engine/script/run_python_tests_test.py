import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import normal_engine
import run_python_tests as runner

SCRIPT = Path(__file__).with_name("run_python_tests.py")


def run_runner(*files, env=None):
    return subprocess.run(
        [sys.executable, str(SCRIPT), *map(str, files)],
        capture_output=True,
        text=True,
        check=False,
        env={**os.environ, **(env or {})},
    )


class RunPythonTestsTest(unittest.TestCase):
    def write_test(self, folder, name, body, header=""):
        path = Path(folder) / name
        path.write_text(header + "import unittest\n\nclass T(unittest.TestCase):\n" + body)
        return path

    def test_skips_are_reported_with_reason_and_count(self):
        with tempfile.TemporaryDirectory() as folder:
            path = self.write_test(
                folder,
                "a_test.py",
                "    @unittest.skip('needs binary')\n    def test_a(self):\n        pass\n"
                "    @unittest.skip('needs binary')\n    def test_b(self):\n        pass\n"
                "    def test_c(self):\n        pass\n",
            )
            result = run_runner(path)
        self.assertEqual(result.returncode, 0)
        self.assertIn("3 tests, 2 skipped", result.stdout)
        self.assertIn("needs binary: a_test.py x2", result.stdout)

    def test_failure_returns_nonzero(self):
        with tempfile.TemporaryDirectory() as folder:
            path = self.write_test(folder, "b_test.py", "    def test_a(self):\n        self.fail('boom')\n")
            result = run_runner(path)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("FAILED: b_test.py", result.stderr)

    def test_per_test_files_are_split_but_counted_once(self):
        with tempfile.TemporaryDirectory() as folder:
            path = self.write_test(
                folder,
                "usi_final_pv_test.py",
                "    @unittest.skip('needs binary')\n    def test_a(self):\n        pass\n"
                "    def test_b(self):\n        pass\n"
                "    def test_c(self):\n        self.fail('boom')\n",
            )
            result = run_runner(path, env={normal_engine.ALLOW_ENV: "1"})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("1 files, 3 tests, 1 skipped, 1 failed files", result.stdout)
        self.assertIn("needs binary: usi_final_pv_test.py x1", result.stdout)
        self.assertIn("FAILED: usi_final_pv_test.py", result.stderr)

    def test_split_files_are_chunked_and_counted_once(self):
        with tempfile.TemporaryDirectory() as folder:
            path = self.write_test(
                folder,
                "c_test.py",
                "    def test_1(self):\n        pass\n"
                "    def test_2(self):\n        pass\n"
                "    @unittest.skip('skipped case')\n    def test_3(self):\n        pass\n"
                "    def test_4(self):\n        self.fail('boom')\n",
                header="# run_python_tests: split=4\n",
            )
            self.assertEqual(runner.split_count(path), 4)
            result = run_runner(path)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("1 files, 4 tests, 1 skipped, 1 failed files", result.stdout)
        self.assertIn("skipped case: c_test.py x1", result.stdout)
        self.assertIn("FAILED: c_test.py", result.stderr)

    def test_missing_engine_fails_instead_of_skipping(self):
        with tempfile.TemporaryDirectory() as folder:
            path = self.write_test(folder, "usi_final_pv_test.py", "    def test_a(self):\n        pass\n")
            result = run_runner(path, env={"KH_USI_ENGINE": str(Path(folder) / "none"), normal_engine.ALLOW_ENV: ""})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("通常engineがない", result.stderr)
        self.assertNotIn("python tests:", result.stdout)

    def test_missing_engine_fails_preflight_for_light_engine_file(self):
        with tempfile.TemporaryDirectory() as folder:
            path = self.write_test(folder, "check_usi_options_ja_test.py", "    def test_a(self):\n        pass\n")
            result = run_runner(path, env={"KH_USI_ENGINE": str(Path(folder) / "none"), normal_engine.ALLOW_ENV: ""})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("通常engineがない", result.stderr)

    def test_missing_engine_can_be_allowed_explicitly(self):
        with tempfile.TemporaryDirectory() as folder:
            path = self.write_test(folder, "usi_final_pv_test.py", "    def test_a(self):\n        pass\n")
            result = run_runner(path, env={"KH_USI_ENGINE": str(Path(folder) / "none"), normal_engine.ALLOW_ENV: "1"})
        self.assertEqual(result.returncode, 0)

    def test_default_test_files_partitions_fast_and_slow(self):
        all_files = {p.name for p in runner.default_test_files("all")}
        fast_files = {p.name for p in runner.default_test_files("fast")}
        slow_files = {p.name for p in runner.default_test_files("slow")}
        self.assertEqual(slow_files, runner.SLOW_FILES | set(runner.SLOW_TESTS))
        self.assertTrue(slow_files.issubset(all_files))
        self.assertEqual(fast_files | slow_files, all_files)
        self.assertEqual(fast_files & slow_files, set(runner.SLOW_TESTS))

    def test_slow_tests_exist_in_per_test_files(self):
        for name, ids in runner.SLOW_TESTS.items():
            self.assertIn(name, runner.PER_TEST_FILES)
            self.assertLessEqual(ids, set(runner.list_test_ids(Path(runner.__file__).parent / name)))


if __name__ == "__main__":
    unittest.main()
