import os
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from job_limit import cap_jobs

SCRIPT_DIR = Path(__file__).resolve().parent
# `--threads` は engine の測定条件なので対象にしない。
FIXED_DEFAULT_RE = re.compile(r'"--(?:\w+-)?(?:jobs|workers)",[^)]*?\bdefault=(\d+)|^JOBS=\$\{\w+:-(\d+)\}', re.M)


def uncapped_defaults(script_dir: Path) -> list[str]:
    """並列数の既定が 3 以上の固定値で、MAX_JOBS で抑えていない箇所を返す。"""
    scripts = [p for p in script_dir.rglob("*") if p.suffix in (".py", ".sh") and not p.name.endswith("_test.py")]
    return [
        f"{path.relative_to(script_dir)}: {value}"
        for path in sorted(scripts)
        for m in FIXED_DEFAULT_RE.finditer(path.read_text())
        if int(value := m.group(1) or m.group(2)) > 2
    ]


class CapJobsTest(unittest.TestCase):
    def test_keeps_default_without_limit(self):
        with mock.patch.dict(os.environ):
            os.environ.pop("MAX_JOBS", None)
            self.assertEqual(cap_jobs(8), 8)

    def test_takes_smaller_of_default_and_limit(self):
        for limit, expected in (("2", 2), ("20", 8)):
            with mock.patch.dict(os.environ, {"MAX_JOBS": limit}):
                self.assertEqual(cap_jobs(8), expected)

    def test_ignores_non_positive_integer(self):
        for limit in ("", "0", "-1", "two"):
            with mock.patch.dict(os.environ, {"MAX_JOBS": limit}):
                self.assertEqual(cap_jobs(8), 8)


class UncappedDefaultsTest(unittest.TestCase):
    def test_scripts_cap_fixed_defaults(self):
        self.assertEqual(uncapped_defaults(SCRIPT_DIR), [], "既定は cap_jobs か job_limit.py を通す")

    def test_detects_fixed_defaults(self):
        sources = {
            "a.py": 'p.add_argument("--jobs", type=int, default=8)\n',
            "agent/b.py": 'p.add_argument(\n    "--workers",\n    type=int,\n    default=6,\n)\n',
            "agent/c.sh": "set -eu\nJOBS=${2:-4}\n",
            "ok.py": 'p.add_argument("--jobs", default=cap_jobs(8))\np.add_argument("--build-jobs", default=2)\n',
            "ok.sh": "JOBS=${JOBS:-$(python3 job_limit.py 8)}\n",
        }
        with tempfile.TemporaryDirectory() as tmp:
            for name, text in sources.items():
                path = Path(tmp) / name
                path.parent.mkdir(exist_ok=True)
                path.write_text(text)
            self.assertEqual(uncapped_defaults(Path(tmp)), ["a.py: 8", "agent/b.py: 6", "agent/c.sh: 4"])


if __name__ == "__main__":
    unittest.main()
