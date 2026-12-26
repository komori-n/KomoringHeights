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
    def clean_env() -> dict[str, str]:
        # SANITIZE と COVERAGE_BUILD が残ると `make test SANITIZE=thread` などの下で test-product-flags が parse エラーになる。
        excluded = (
            "HEAVY_LOCK_DIR",
            "KH_HEAVY_LOCK_HELD",
            "MAKEFLAGS",
            "MAKEOVERRIDES",
            "SANITIZE",
            "COVERAGE_BUILD",
        )
        return {k: v for k, v in os.environ.items() if k not in excluded}

    @classmethod
    def resolve_heavy_lock_dir(cls, *make_args: str, env_override: str | None = None) -> str:
        env = cls.clean_env()
        if env_override is not None:
            env["HEAVY_LOCK_DIR"] = env_override
        result = subprocess.run(
            ["make", "--no-print-directory", "-f", "Makefile", "-f", "-", "__print_heavy_lock_dir", *make_args],
            input="__print_heavy_lock_dir:\n\t@printf '%s' '$(HEAVY_LOCK_DIR)'\n",
            cwd=USER_ENGINE_DIR,
            env=env,
            capture_output=True,
            text=True,
            check=True,
        )
        return result.stdout

    @classmethod
    def dry_run(cls, lock_dir: str, target: str) -> int:
        # ロックを取る recipe は `+` 付きなので -n でも実行される。run-<target> は展開だけになる。
        return subprocess.run(
            ["make", "-n", target, f"HEAVY_LOCK_DIR={lock_dir}", "HEAVY_LOCK_TIMEOUT=0"],
            cwd=USER_ENGINE_DIR,
            env=cls.clean_env(),
            capture_output=True,
            check=False,
        ).returncode

    def test_default_lock_dir_is_under_git_common_dir(self) -> None:
        common_dir = subprocess.run(
            ["git", "rev-parse", "--path-format=absolute", "--git-common-dir"],
            cwd=USER_ENGINE_DIR,
            capture_output=True,
            text=True,
            check=True,
        ).stdout.strip()
        expected = str(Path(common_dir) / "kh-locks")
        self.assertEqual(self.resolve_heavy_lock_dir(), expected)

    def test_lock_dir_can_be_overridden_by_env_or_make_arg(self) -> None:
        self.assertEqual(self.resolve_heavy_lock_dir(env_override="/tmp/custom-env-locks"), "/tmp/custom-env-locks")
        self.assertEqual(
            self.resolve_heavy_lock_dir("HEAVY_LOCK_DIR=/tmp/custom-arg-locks", env_override="/tmp/custom-env-locks"),
            "/tmp/custom-arg-locks",
        )

    def test_each_target_waits_only_for_its_own_lock(self) -> None:
        targets = {
            "heavy-build.lock": ("lint-full", "test-product-flags"),
            "heavy-regression.lock": ("test-pv-regressions", "test-pv-regressions-heavy", "test-assert-engine"),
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
