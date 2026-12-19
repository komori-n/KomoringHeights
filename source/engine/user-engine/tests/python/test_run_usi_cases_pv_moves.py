"""run_usi_cases.py の pv_prefix / forbidden_pv_moves 検査と go byoyomi の手順の抽出の単体テスト。"""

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


class ByoyomiPvTest(unittest.TestCase):
    # short1000 #551 を go byoyomi・MultiPV=3 で読んだ出力の抜粋。multipv の無い最後の行は、multipv 1 の行を
    # 選ぶことを見るために 6g5f に変えてある。
    MULTIPV3 = [
        "info depth 3 seldepth 3 score mate 15 multipv 1 pv 3f2g 3h3i 7g7i 3i2h 7i7h P*6h 7h6h P*5h 6h5h 2h1i "
        "5h1h 1i2i 5g5i S*3i 6g5f",
        "info depth 8 seldepth 38 score mate 15 multipv 2 pv 6g5f P*4g 5f4g 3h3i 7g7i S*4i 7i4i 3i4i S*3h 4i3i "
        "5g5i 3i2h 4g3g 2h1g 3g2g",
        "info depth 1 seldepth 42 score mate -9999 multipv 3 pv 3f4g 3h2h",
        "info string kh_pv_quality exit=root_retsq_line origin=root_retsq_line",
        "info score mate 15 pv 6g5f P*4g 5f4g 3h3i 7g7i S*4i 7i4i 3i4i S*3h 4i3i 5g5i 3i2h 4g3g 2h1g 3g2g",
        "bestmove 3f2g",
    ]

    def test_multipv1_line_wins_over_final_line(self):
        pv, mate_len = runner.byoyomi_pv(self.MULTIPV3)
        self.assertEqual(pv[:2], ["3f2g", "3h3i"])
        self.assertEqual(mate_len, 15)
        expected = {"result": "proven", "mate_len": 15, "pv_prefix": "3f2g 3h3i"}
        self.assertEqual(runner.judge("checkmate " + " ".join(pv), mate_len, expected, False), ("pass", []))

    def test_single_pv_uses_last_line_without_multipv(self):
        lines = ["info depth 1 score mate 5 pv 2g2f 8c8d 2f2e 8d8e 2e2d", "info score mate 3 pv 7g7f 3c3d 2g2f"]
        self.assertEqual(runner.byoyomi_pv(lines), (["7g7f", "3c3d", "2g2f"], 3))

    def test_mate_len_needs_exact_mate_score_of_pv_length(self):
        for line in (
            "info score mate 3 lowerbound pv 7g7f 3c3d 2g2f",
            "info score mate 5 pv 7g7f 3c3d 2g2f",
            "info score cp 100 pv 7g7f 3c3d 2g2f",
            "info score mate -3 pv 7g7f 3c3d 2g2f",
        ):
            with self.subTest(line=line):
                self.assertEqual(runner.byoyomi_pv([line]), (["7g7f", "3c3d", "2g2f"], None))
        self.assertEqual(runner.byoyomi_pv(["info string pv 7g7f", "bestmove 7g7f"]), ([], None))


if __name__ == "__main__":
    unittest.main()
