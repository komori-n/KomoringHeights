import stat
import sys
import tempfile
import unittest
from pathlib import Path

import check_usi_smoke as smoke
import normal_engine


def _write_fake_engine(folder: Path, name: str, body: str) -> Path:
    script = folder / name
    script.write_text(f"#!{sys.executable}\n{body}\n", encoding="utf-8")
    script.chmod(script.stat().st_mode | stat.S_IXUSR)
    return script


class CheckUsiSmokeUnitTest(unittest.TestCase):
    def test_valid_mate_line(self):
        self.assertTrue(smoke.is_valid_mate_line("checkmate R*8e 9e8e R*8f 8e9e 4b5a"))
        self.assertTrue(smoke.is_valid_mate_line("checkmate 7d7b+"))
        self.assertFalse(smoke.is_valid_mate_line("checkmate nomate"))
        self.assertFalse(smoke.is_valid_mate_line("checkmate timeout"))
        self.assertFalse(smoke.is_valid_mate_line("checkmate notimplemented"))
        self.assertFalse(smoke.is_valid_mate_line("checkmate "))
        self.assertFalse(smoke.is_valid_mate_line("bestmove R*8e"))

    def test_fails_on_startup_crash(self):
        with tempfile.TemporaryDirectory() as folder:
            fake = _write_fake_engine(Path(folder), "crash.py", "import sys; sys.exit(5)")
            ok, summary, _ = smoke.run_smoke(fake, timeout_sec=5.0)
            self.assertFalse(ok)
            self.assertIn("before usiok", summary)
            self.assertIn("exit_code=5", summary)

    def test_fails_on_hang(self):
        with tempfile.TemporaryDirectory() as folder:
            fake = _write_fake_engine(Path(folder), "hang.py", "import time; time.sleep(10)")
            ok, summary, _ = smoke.run_smoke(fake, timeout_sec=0.3)
            self.assertFalse(ok)
            self.assertIn("timed out", summary)

    def test_fails_on_nomate_or_timeout_result(self):
        body = """
import sys
for raw in sys.stdin:
    cmd = raw.strip()
    if cmd == "usi":
        print("id name Fake", flush=True)
        print("usiok", flush=True)
    elif cmd == "isready":
        print("readyok", flush=True)
    elif cmd.startswith("go mate"):
        print("checkmate nomate", flush=True)
    elif cmd == "quit":
        break
"""
        with tempfile.TemporaryDirectory() as folder:
            fake = _write_fake_engine(Path(folder), "nomate.py", body)
            ok, summary, _ = smoke.run_smoke(fake, timeout_sec=5.0)
            self.assertFalse(ok)
            self.assertIn("nomate", summary)

    def test_fails_on_nonzero_exit_after_quit(self):
        body = """
import sys
for raw in sys.stdin:
    cmd = raw.strip()
    if cmd == "usi":
        print("id name Fake", flush=True)
        print("usiok", flush=True)
    elif cmd == "isready":
        print("readyok", flush=True)
    elif cmd.startswith("go mate"):
        print("checkmate G*5b", flush=True)
    elif cmd == "quit":
        sys.exit(2)
"""
        with tempfile.TemporaryDirectory() as folder:
            fake = _write_fake_engine(Path(folder), "badexit.py", body)
            ok, summary, _ = smoke.run_smoke(fake, timeout_sec=5.0)
            self.assertFalse(ok)
            self.assertIn("non-zero", summary)


class NormalEngineSmokeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        reason = normal_engine.problem()
        if reason is None:
            return
        if normal_engine.allow_missing():
            raise unittest.SkipTest(f"{normal_engine.ALLOW_ENV}=1: {reason}")
        raise AssertionError(reason)

    def test_smoke_and_usi_hash_resize_across_isready(self):
        ok, summary, transcript = smoke.run_smoke(
            normal_engine.engine_path(),
            hash_mb=16,
            extra_hash_mb=32,
            threads=1,
            mate_ms=10000,
            timeout_sec=30.0,
        )
        self.assertTrue(ok, f"{summary}\n" + "\n".join(transcript))


if __name__ == "__main__":
    unittest.main()
