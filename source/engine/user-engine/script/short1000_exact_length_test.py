#!/usr/bin/env python3
"""short1000 の手数固定 fixture(tests/integration/short1000_exact_length.yaml)を通常 engine で確かめる。

各問は KH の手数が exact_memo_probe の最短手数と DB 手数に一致し、速く解ける。手数が1手でも変わると
`mate_len` の完全一致で落ちる。engine は局面ごとに起動し、Threads=1 のまま複数の局面を並列に流す。
"""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import normal_engine
import run_usi_cases as runner
from job_limit import cap_jobs

FIXTURE = Path(__file__).resolve().parent.parent / "tests/integration/short1000_exact_length.yaml"
MIN_CASES = 30
# 全問の最大は約250万 node。時間でなく node 数で打ち切り、負荷で手数が変わらないようにする。
NODES_LIMIT = 20_000_000
# 他の Python テストも同時に走るので、全 CPU は使わない。
JOBS = cap_jobs(min(8, os.cpu_count() or 1))


def run_fixture(case_file):
    proc = subprocess.run(
        [
            sys.executable,
            str(Path(runner.__file__).resolve()),
            str(case_file),
            "--engine",
            str(normal_engine.engine_path().resolve()),
            "--threads",
            "1",
            "--hash",
            "16",
            "--nodes-limit",
            str(NODES_LIMIT),
            "--jobs",
            str(JOBS),
            "--timeout-sec",
            "600",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    rows = [json.loads(line) for line in proc.stdout.splitlines() if line.startswith("{")]
    return proc.returncode, rows


class Short1000ExactLengthTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        reason = normal_engine.problem()
        if reason is None:
            return
        if normal_engine.allow_missing():
            raise unittest.SkipTest(f"{normal_engine.ALLOW_ENV}=1: {reason}")
        raise AssertionError(reason)

    def test_fixture_pins_exact_mate_len(self):
        _, cases = runner.load_cases(FIXTURE)
        self.assertGreaterEqual(len(cases), MIN_CASES)
        for case in cases:
            self.assertIsInstance(case["expected"].get("mate_len"), int, case["name"])

    def test_all_cases_keep_exact_length(self):
        code, rows = run_fixture(FIXTURE)
        _, cases = runner.load_cases(FIXTURE)
        self.assertEqual(len(rows), len(cases))
        bad = [
            (r["name"], r["mate_len"], r["expected"]["mate_len"], r["reasons"]) for r in rows if r["status"] != "pass"
        ]
        self.assertEqual(bad, [])
        self.assertEqual(code, 0)

    def test_wrong_length_makes_runner_fail(self):
        # 全問を流すと負荷の高いときに別の問が時間切れで落ちるので、手数を変えた先頭の1問だけを流す。
        text = FIXTURE.read_text()
        first = text.index("mate_len: ")
        end = text.index("\n", first)
        value = int(text[first + len("mate_len: ") : end])
        second_case = text.find("\n    - name: ", end)
        rest = text[end:] if second_case < 0 else text[end : second_case + 1]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "wrong.yaml"
            path.write_text(text[:first] + f"mate_len: {value + 2}" + rest)
            code, rows = run_fixture(path)
        self.assertEqual(len(rows), 1)
        failed = [r for r in rows if r["status"] == "fail"]
        self.assertEqual(len(failed), 1)
        self.assertEqual(failed[0]["reasons"], ["wrong_len"])
        self.assertEqual(code, 1)


if __name__ == "__main__":
    unittest.main()
