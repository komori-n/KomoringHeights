"""run_usi_cases.py の pv_prefix / forbidden_pv_moves 検査の単体テスト。"""

import importlib
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "script"))
runner = importlib.import_module("run_usi_cases")


class PvMoveChecksTest(unittest.TestCase):
    def test_forbidden_pv_moves_and_pv_prefix(self):
        expected = {
            "result": "proven",
            "pv_prefix": "6a5a 4a3a",
            "forbidden_pv_moves": [{"after": "6a5a 4a3a 3e3d", "move": "R*3c"}],
        }
        good = "checkmate 6a5a 4a3a 3e3d 3a2a G*3b"
        self.assertEqual(runner.judge(good, 5, expected, False), ("pass", []))
        bad = "checkmate 6a5a 4a3a 3e3d R*3c G*3b"
        self.assertEqual(runner.judge(bad, 5, expected, False), ("fail", ["forbidden_pv_move"]))
        other = "checkmate 6a5a 4a3a 3e3c R*3c G*3b"
        self.assertEqual(runner.judge(other, 5, expected, False), ("pass", []))
        self.assertEqual(runner.judge("checkmate 6a5a 5a4a", 2, expected, False), ("fail", ["pv_prefix_mismatch"]))


if __name__ == "__main__":
    unittest.main()
