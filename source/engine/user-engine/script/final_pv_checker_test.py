import signal
import subprocess
import unittest
from unittest.mock import patch

import final_pv_checker as target


class FinalPvCheckerTest(unittest.TestCase):
    def test_final_checker_timeout_and_interruption_fail_closed(self):
        with patch.object(target.subprocess, "run", side_effect=subprocess.TimeoutExpired("checker", 30)):
            self.assertEqual(target.verify_final_pv("checker", "sfen", ["R*8e"])["reason"], "checker_unavailable")
        with patch.object(
            target.subprocess, "run", return_value=subprocess.CompletedProcess([], -signal.SIGTERM, "", "")
        ):
            self.assertFalse(target.verify_final_pv("checker", "sfen", ["R*8e"])["pass"])

    def test_final_checker_recognizes_only_known_terminal_results(self):
        from types import SimpleNamespace

        sfen = "test"
        moves = ["R*8e"]
        for output, passed, terminal in (
            ("valid strict mate", True, "strict"),
            ("valid certified capture mate immediate", True, "immediate"),
            ("valid certified capture mate descending_long_effect", True, "descending_long_effect"),
            ("valid certified capture mate actual_capture_tree", True, "actual_capture_tree"),
            ("valid certified capture mate unknown", False, None),
        ):
            with (
                self.subTest(output=output),
                patch.object(
                    target.subprocess, "run", return_value=SimpleNamespace(returncode=0, stdout=output, stderr="")
                ) as run,
            ):
                result = target.verify_final_pv("checker", sfen, moves)
                self.assertEqual(result["pass"], passed)
                self.assertEqual(result.get("terminal"), terminal)
                self.assertIn("--certified-terminal", run.call_args.args[0])

    def test_history_checker_rejects_syntax_and_reports_failure(self):
        with self.assertRaises(ValueError):
            target.verify_history("checker", "sfen", ["bad"])
        failed = subprocess.CompletedProcess([], 3, stdout="", stderr="illegal history move")
        with patch.object(target.subprocess, "run", return_value=failed):
            with self.assertRaisesRegex(ValueError, "illegal history move"):
                target.verify_history("checker", "sfen", ["6c9c"])


if __name__ == "__main__":
    unittest.main()
