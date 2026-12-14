#!/usr/bin/env python3
"""ロックファイルを排他で取ってからコマンドを実行する（`flock -w <秒> -E <code>` の代わり）。

macOS には `flock(1)` がないため、Python の `fcntl.flock` で同じことをする。
ロックを取ったら、ロックのfdを継承させたままコマンドへ exec する。
コマンドが終わってfdが閉じるとロックが外れる。

使い方: heavy_lock.py --timeout <秒> --timeout-exit <code> <lockfile> <command> [args...]
"""

import argparse
import fcntl
import os
import sys
import time


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--timeout", type=float, required=True, help="ロック待ちの上限（秒）")
    parser.add_argument("--timeout-exit", type=int, required=True, help="待ちが上限を超えたときの終了コード")
    parser.add_argument("lockfile")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not args.command:
        parser.error("command が必要")

    fd = os.open(args.lockfile, os.O_RDWR | os.O_CREAT, 0o666)
    deadline = time.monotonic() + args.timeout
    while True:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            break
        except BlockingIOError:
            if time.monotonic() >= deadline:
                return args.timeout_exit
            time.sleep(0.5)

    os.set_inheritable(fd, True)
    try:
        os.execvp(args.command[0], args.command)
    except OSError as e:
        print(f"heavy_lock.py: {args.command[0]}: {e}", file=sys.stderr)
        return 127


if __name__ == "__main__":
    sys.exit(main())
