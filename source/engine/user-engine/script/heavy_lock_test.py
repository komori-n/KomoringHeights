#!/usr/bin/env python3
import fcntl
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name("heavy_lock.py")
USER_ENGINE_DIR = SCRIPT.parent.parent


def run_locked(lock: Path, *command: str, timeout: str = "5") -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(SCRIPT), "--timeout", timeout, "--timeout-exit", "75", str(lock), *command],
        capture_output=True,
        text=True,
        check=False,
    )


class HeavyLockTest(unittest.TestCase):
    def test_runs_command_and_returns_its_status(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            lock = Path(tmp) / "a.lock"
            result = run_locked(lock, sys.executable, "-c", "import sys; print('ran'); sys.exit(3)")
            self.assertEqual(result.returncode, 3)
            self.assertEqual(result.stdout.strip(), "ran")
            self.assertTrue(lock.exists())

    def test_command_holds_the_lock(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            lock = Path(tmp) / "a.lock"
            probe = (
                "import fcntl, os, sys\n"
                f"fd = os.open({str(lock)!r}, os.O_RDWR)\n"
                "try:\n"
                "    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n"
                "except BlockingIOError:\n"
                "    sys.exit(0)\n"
                "sys.exit(1)\n"
            )
            result = run_locked(lock, sys.executable, "-c", probe)
            self.assertEqual(result.returncode, 0, "lock must stay held while the command runs")

    def test_times_out_with_given_exit_code(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            lock = Path(tmp) / "a.lock"
            fd = os.open(lock, os.O_RDWR | os.O_CREAT)
            try:
                fcntl.flock(fd, fcntl.LOCK_EX)
                result = run_locked(lock, "true", timeout="0.2")
            finally:
                os.close(fd)
            self.assertEqual(result.returncode, 75)


class MakefileLockWiringTest(unittest.TestCase):
    @staticmethod
    def dry_run(lock_dir: str, target: str) -> int:
        # SANITIZE と COVERAGE_BUILD が残ると `make test SANITIZE=thread` などの下で test-product-flags が parse エラーになる。
        excluded = ("KH_HEAVY_LOCK_HELD", "MAKEFLAGS", "MAKEOVERRIDES", "SANITIZE", "COVERAGE_BUILD")
        env = {k: v for k, v in os.environ.items() if k not in excluded}
        # ロックを取る recipe は `+` 付きなので -n でも実行される。run-<target> は展開だけになる。
        return subprocess.run(
            ["make", "-n", target, f"HEAVY_LOCK_DIR={lock_dir}", "HEAVY_LOCK_TIMEOUT=0"],
            cwd=USER_ENGINE_DIR,
            env=env,
            capture_output=True,
            check=False,
        ).returncode

    def test_each_target_waits_only_for_its_own_lock(self) -> None:
        targets = {
            "heavy-build.lock": ("lint-full", "test-product-flags"),
            "heavy-regression.lock": ("test-pv-regressions", "test-assert-engine"),
        }
        for held in targets:
            with tempfile.TemporaryDirectory() as tmp:
                fd = os.open(Path(tmp) / held, os.O_RDWR | os.O_CREAT)
                try:
                    fcntl.flock(fd, fcntl.LOCK_EX)
                    for lock, names in targets.items():
                        for target in names:
                            with self.subTest(held=held, target=target):
                                check = self.assertNotEqual if lock == held else self.assertEqual
                                check(self.dry_run(tmp, target), 0)
                finally:
                    os.close(fd)


if __name__ == "__main__":
    unittest.main()
