"""実binary（exact_memo_probe）の引数と SFEN の検査。`make test-binary` が build して実行する。"""

import json
import subprocess
import unittest
from pathlib import Path

PROBE = Path(__file__).resolve().parents[2] / "out" / "exact_memo_probe"
MATE3 = "9/5G2k/7R1/9/5B3/9/9/9/9 b N 1"


def run(*args: str, sfen: str = MATE3) -> subprocess.CompletedProcess:
    return subprocess.run([str(PROBE), "--sfen", sfen, *args], capture_output=True, text=True, timeout=60, check=False)


class ExactMemoProbeArgumentTest(unittest.TestCase):
    def test_valid_arguments(self):
        for cap, verdict in (("4", "yes"), ("3", "yes"), ("1", "no"), ("-1", "no")):
            with self.subTest(cap=cap):
                result = run("--mode", "within", "--cap", cap)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(json.loads(result.stdout)["verdict"], verdict)
        result = run("--mode", "shortest")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["T_memo"], 3)
        # 手数を省いた SFEN も受け付ける。
        self.assertEqual(run("--mode", "shortest", sfen=MATE3[:-2]).returncode, 0)

    def test_invalid_arguments(self):
        cases = (
            ("--mode", "within"),
            ("--mode", "within", "--cap"),
            ("--mode", "within", "--cap", "4x"),
            ("--mode", "shortest", "--max-cap", ""),
            ("--mode", "shortest", "--unknown"),
            ("--mode", "shortst"),
            ("--mode", "shortest", "--rule", "unknown"),
        )
        for args in cases:
            with self.subTest(args=args):
                result = run(*args)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertEqual(result.stdout, "")

    def test_invalid_sfen(self):
        cases = (
            "",
            "garbage",
            f"sfen {MATE3}",
            "9/5G2k/7R1/9/5B3/9/9/9 b N 1",
            "9/5G2k/7R1/9/5B3/9/9/9/99 b N 1",
            "9/5G2k/7R1/9/5B3/9/9/9/9 x N 1",
            "9/5G2k/7R1/9/5B3/9/9/9/9 b K 1",
            "9/5G2k/7R1/9/5B3/9/9/9/9 b 3R 1",
            "9/5G2k/7R1/9/5B3/9/9/9/9 b N x",
            "9/5G3/7R1/9/5B3/9/9/9/9 b N 1",
            "8k/8R/9/9/9/9/9/9/9 b - 1",
        )
        for sfen in cases:
            with self.subTest(sfen=sfen):
                result = run("--mode", "shortest", sfen=sfen)
                self.assertEqual(result.returncode, 2, result.stderr)


if __name__ == "__main__":
    unittest.main()
