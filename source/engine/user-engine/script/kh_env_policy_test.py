"""`srcs/komori` がエンジンの環境変数を読まないことを検査する。"""

import re
import unittest
from pathlib import Path

SRCS = Path(__file__).resolve().parents[1] / "srcs" / "komori"


def source_files():
    return sorted(path for path in SRCS.rglob("*") if path.suffix in (".cpp", ".hpp", ".h"))


class KhEnvPolicyTest(unittest.TestCase):
    def test_getenv_is_not_called(self):
        offenders = [str(path.relative_to(SRCS)) for path in source_files() if "getenv" in path.read_text()]
        self.assertEqual(offenders, [], "エンジンは環境変数を読まない。設定は SearchParameterFile の JSON で渡す")

    def test_no_environment_variable_names(self):
        offenders = [
            str(path.relative_to(SRCS)) for path in source_files() if re.search(r'"KH_[A-Z0-9_]+"', path.read_text())
        ]
        self.assertEqual(offenders, [])


if __name__ == "__main__":
    unittest.main()
