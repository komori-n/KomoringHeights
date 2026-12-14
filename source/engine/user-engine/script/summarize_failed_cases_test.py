import io
import unittest
from contextlib import redirect_stdout
from unittest import mock

import summarize_failed_cases


class SummarizeFailedCasesTest(unittest.TestCase):
    def run_main(self, text: str) -> str:
        out = io.StringIO()
        with mock.patch("sys.argv", ["x", "a.yaml"]), mock.patch("sys.stdin", io.StringIO(text)), redirect_stdout(out):
            summarize_failed_cases.main()
        return out.getvalue()

    def test_prints_only_failures(self) -> None:
        text = (
            '{"name": "ok", "status": "pass"}\n'
            '{"name": "bad", "status": "fail", "reasons": ["too_short", "wrong_len"]}\n'
            "not json\n"
            '{"schema": "summary", "summary": {}}\n'
        )
        self.assertEqual(self.run_main(text), "FAILED a.yaml bad: too_short,wrong_len\n")


if __name__ == "__main__":
    unittest.main()
