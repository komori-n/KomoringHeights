#!/usr/bin/env python3
"""commit-msg hook の検査。

サブコマンド:
  subject-ascii <msgfile>      件名(最初の非コメント行)が ASCII だけか検査する
"""

import argparse
import sys
from pathlib import Path


def strip_comments(message: str) -> str:
    return "\n".join(line for line in message.splitlines() if not line.startswith("#"))


def check_subject_ascii(message: str) -> list[str]:
    lines = strip_comments(message).splitlines()
    subject = next((line for line in lines if line.strip()), "")
    if subject.isascii():
        return []
    return [f"commit 件名は ASCII(英語)だけで書いてください: {subject!r}"]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("subject-ascii").add_argument("msgfile")
    args = parser.parse_args(argv)

    errors = check_subject_ascii(Path(args.msgfile).read_text(encoding="utf-8"))
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
