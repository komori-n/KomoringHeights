"""実binary（pv_mate1_scan）を使う最終PV検査のテスト。

通常の `make test` には含めず、`make test-binary` で実行する。binaryが無いときは skip せず失敗する。
`make test-binary` が build してから実行する。KH_FINAL_PV_CHECKER で別のbinaryを指定できる。
"""

import os
import subprocess
import unittest
from pathlib import Path

import final_pv_checker as target

REAL_FINAL_CHECKER = Path(os.environ.get("KH_FINAL_PV_CHECKER", target.DEFAULT_FINAL_PV_CHECKER))


class RealFinalCheckerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not REAL_FINAL_CHECKER.is_file():
            raise AssertionError(f"pv_mate1_scan がない: {REAL_FINAL_CHECKER}。先に build する")

    def test_real_final_checker_rejects_illegal_and_nonterminal_lines(self):
        sfen = "+P2+Rb1gnl/7k1/n1p1+Bp1pp/p5p2/1p1pP2P1/2+s6/PsNGSPP1P/3KG4/L5RNL b SL3Pg 83"
        moves = "5c3a 2b3a 6a5a G*4a S*4b 3a2b B*3a 4a3a 5a3a 2b1b G*2b".split()
        self.assertTrue(target.verify_final_pv(REAL_FINAL_CHECKER, sfen, moves)["pass"])
        for bad in (moves[:-1], moves[:1] + ["1a1b"], ["bogus"]):
            self.assertFalse(target.verify_final_pv(REAL_FINAL_CHECKER, sfen, bad)["pass"])

    def test_real_final_checker_certified_strict_and_invalid(self):
        sfen = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1"
        certified = "R*8e 9e8e R*8f 8e9e 4b5a".split()
        strict = "7g8f 9e8d R*8e 8d7c R*7d 7c6b 7d7b+".split()
        self.assertEqual(
            target.verify_final_pv(REAL_FINAL_CHECKER, sfen, certified)["terminal"], "descending_long_effect"
        )
        self.assertEqual(target.verify_final_pv(REAL_FINAL_CHECKER, sfen, strict)["terminal"], "strict")
        for moves in (certified[:3], certified[:2] + ["1a1b"]):
            self.assertFalse(target.verify_final_pv(REAL_FINAL_CHECKER, sfen, moves)["pass"])
        command = [str(REAL_FINAL_CHECKER), "--verify-pv", "--sfen", sfen, "--moves"]
        self.assertEqual(subprocess.run(command + [" ".join(certified)], capture_output=True).returncode, 3)
        self.assertEqual(subprocess.run(command + [" ".join(strict)], capture_output=True).returncode, 0)

    def test_real_final_checker_actual_capture_tree(self):
        sfen = "9/9/9/9/4B4/5+R3/7+b1/7Sk/6S2 b r4g2s4n4l18p 1"
        moves = "2h2g 1h2g B*4e 2g1g 5e4d".split()
        result = target.verify_final_pv(REAL_FINAL_CHECKER, sfen, moves, history=[])
        self.assertEqual(result, {"pass": True, "reason": None, "terminal": "actual_capture_tree"})
        self.assertFalse(target.verify_final_pv(REAL_FINAL_CHECKER, sfen, moves[:-1], history=[])["pass"])

    def test_real_checker_counts_terminal_attacker_hand(self):
        template = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b {} 1"
        moves = "7g8f 9e8d R*8e 8d7c R*7d 7c6b 7d7b+".split()
        for hand, unused in (("2Rb3g3s4n4l17p", 0), ("2RPb3g3s4n4l16p", 1)):
            with self.subTest(hand=hand):
                result = target.verify_final_pv(
                    REAL_FINAL_CHECKER, template.format(hand), moves, history=[], report_unused=True
                )
                self.assertEqual(result, {"pass": True, "reason": None, "terminal": "strict", "unused": unused})

    def test_real_checker_rejects_moves_not_in_legal_list(self):
        command = [str(REAL_FINAL_CHECKER), "--sfen", "9/5G2k/7R1/9/5B3/9/9/9/9 b N 1", "--moves"]
        for mode in ([], ["--probe-current"], ["--verify-pv"]):
            for move in ("resign", "win", "0000", "1a1a"):
                with self.subTest(mode=mode, move=move):
                    result = subprocess.run(command + [move] + mode, capture_output=True, check=False)
                    self.assertEqual(result.returncode, 3)
        for mode in ([], ["--probe-current"]):
            with self.subTest(mode=mode):
                result = subprocess.run(command + ["2c2b+"] + mode, capture_output=True, check=False)
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_real_history_final_and_repetition_rejection(self):
        sfen = "k8/9/3+R5/9/9/9/8+B/9/9 b Rb4g4s4n4l18p 1"
        history = ["6c9c", "9a8a"]
        self.assertEqual(
            target.verify_history(REAL_FINAL_CHECKER, sfen, history),
            "1k7/9/+R8/9/9/9/8+B/9/9 b Rb4g4s4n4l18p 3",
        )
        self.assertTrue(target.verify_final_pv(REAL_FINAL_CHECKER, sfen, ["R*7a"], history=history)["pass"])
        self.assertFalse(target.verify_final_pv(REAL_FINAL_CHECKER, sfen, ["R*5e"], history=history)["pass"])
        with self.assertRaisesRegex(ValueError, "illegal history"):
            target.verify_history(REAL_FINAL_CHECKER, sfen, history + ["9a9b"])
        quiet = "4k4/9/9/9/9/9/9/9/4K4 b - 1"
        with self.assertRaisesRegex(ValueError, "fourfold repetition"):
            target.verify_history(REAL_FINAL_CHECKER, quiet, ["5i6i", "5a6a", "6i5i", "6a5a"] * 3)
        checks = "k8/R8/9/9/9/9/9/9/4K4 w - 1"
        with self.assertRaisesRegex(ValueError, "perpetual check"):
            target.verify_history(REAL_FINAL_CHECKER, checks, ["9a8a", "9b8b", "8a9a", "8b9b"] * 3)


if __name__ == "__main__":
    unittest.main()
