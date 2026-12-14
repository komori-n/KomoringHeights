import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name("run_test_with_timeout.py")


def run_wrapper(timeout, *command):
    return subprocess.run([sys.executable, str(SCRIPT), str(timeout), *command], capture_output=True, text=True)


class RunTestWithTimeoutTest(unittest.TestCase):
    def test_exit_code_is_passed_through(self):
        self.assertEqual(run_wrapper(10, sys.executable, "-c", "raise SystemExit(0)").returncode, 0)
        self.assertEqual(run_wrapper(10, sys.executable, "-c", "raise SystemExit(7)").returncode, 7)

    def test_signal_death_is_reported_as_128_plus_signal(self):
        code = "import os, signal; os.kill(os.getpid(), signal.SIGSEGV)"
        self.assertEqual(run_wrapper(10, sys.executable, "-c", code).returncode, 128 + 11)

    def test_timeout_returns_124_and_kills_descendant_ignoring_sigterm(self):
        with tempfile.TemporaryDirectory() as directory:
            pid_file = Path(directory) / "child.pid"
            child = "import signal, time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(60)"
            parent = (
                "import subprocess, sys, time\n"
                f"c = subprocess.Popen([sys.executable, '-c', {child!r}])\n"
                f"open({str(pid_file)!r}, 'w').write(str(c.pid))\n"
                "time.sleep(60)\n"
            )
            started = time.monotonic()
            result = run_wrapper(1, sys.executable, "-c", parent)
            self.assertEqual(result.returncode, 124)
            self.assertLess(time.monotonic() - started, 30)
            pid = int(pid_file.read_text())
            for _ in range(50):
                alive = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True).stdout
                if not alive.strip() or alive.strip().startswith("Z"):
                    break
                time.sleep(0.1)
            self.assertTrue(not alive.strip() or alive.strip().startswith("Z"), alive)


if __name__ == "__main__":
    unittest.main()
