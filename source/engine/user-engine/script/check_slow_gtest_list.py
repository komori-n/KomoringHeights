#!/usr/bin/env python3
"""tests/slow_gtests.txt を読み、gtest の --gtest_filter 用の文字列を出力する。

`--list-tests` の出力（`kh-test --gtest_list_tests`）を標準入力から受け取り、
一致するテストが 1 件もないパターン（改名や削除で古くなったもの）があれば失敗する。

使い方:
  ./kh-test --gtest_list_tests | python3 script/check_slow_gtest_list.py tests/slow_gtests.txt
"""

import fnmatch
import sys
from pathlib import Path


def read_patterns(path: Path) -> list[str]:
    patterns = []
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            patterns.append(line)
    return patterns


def parse_listed_tests(listing: str) -> list[str]:
    """`--gtest_list_tests` の出力から `Suite.Test` 形式の完全名を取り出す。"""
    tests = []
    suite = ""
    for line in listing.splitlines():
        if not line.strip():
            continue
        name = line.split("#", 1)[0].rstrip()
        if not line.startswith(" "):
            suite = name.strip()
        else:
            tests.append(suite + name.strip())
    return tests


def find_stale_patterns(patterns: list[str], tests: list[str]) -> list[str]:
    return [p for p in patterns if not any(fnmatch.fnmatchcase(t, p) for t in tests)]


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    patterns = read_patterns(Path(argv[1]))
    stale = find_stale_patterns(patterns, parse_listed_tests(sys.stdin.read()))
    if stale:
        print("tests/slow_gtests.txt に一致するテストがない行があります:", file=sys.stderr)
        for pattern in stale:
            print(f"  {pattern}", file=sys.stderr)
        return 1
    print(":".join(patterns))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
