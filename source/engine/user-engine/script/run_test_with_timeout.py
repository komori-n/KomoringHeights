#!/usr/bin/env python3
"""timeout(1)がない環境（macOSなど）向けに、テストを制限時間内に実行する。

使い方: run_test_with_timeout.py SECONDS COMMAND [ARG...]
GNU `timeout --kill-after=5s` と同様に、超過時はSIGTERM、5秒後にSIGKILLを
プロセスグループ全体へ送り、終了コード124を返す。
"""

import os
import signal
import subprocess
import sys

KILL_AFTER_SEC = 5


def kill_group(pgid, sig):
    try:
        os.killpg(pgid, sig)
    except ProcessLookupError:
        pass


def terminate_group(process):
    kill_group(process.pid, signal.SIGTERM)
    try:
        process.wait(timeout=KILL_AFTER_SEC)
    except subprocess.TimeoutExpired:
        pass
    # 親が先に終了しても、SIGTERMを無視した子孫が残り得るため常にSIGKILLを送る。
    kill_group(process.pid, signal.SIGKILL)
    process.wait()


def main(argv):
    timeout = float(argv[1])
    process = subprocess.Popen(argv[2:], start_new_session=True)

    def on_signal(signum, _frame):
        terminate_group(process)
        sys.exit(128 + signum)

    for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(signum, on_signal)

    try:
        returncode = process.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        terminate_group(process)
        return 124
    # 正常終了後も、残った子孫があれば回収する。
    kill_group(process.pid, signal.SIGKILL)
    return 128 - returncode if returncode < 0 else returncode


if __name__ == "__main__":
    sys.exit(main(sys.argv))
