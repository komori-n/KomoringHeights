#!/usr/bin/env python3
"""user-engine/srcs 配下の C++ ファイルの行数がしきい値を超えていないか検査する。

しきい値は srcs 配下の全ファイルの行数の p99 (導入時)。clang-tidy にはファイル行数の
チェックがないため、pre-commit から呼ぶ。既存の超過ファイルは、ファイル先頭
10 行以内に `// check-file-lines: ignore 理由` の行コメントを置いて除外する。
`check_lint_baseline.py` と同じ正規表現で照合するので、文字列や別の位置の記述では除外されない。除外を増やすには
`lint-baseline.json` の更新が必要で、基準値を上げる理由は commit message に書く (`check_lint_baseline.py`)。

使い方:
  python3 script/check_file_lines.py [ファイル ...]   # 省略時は srcs 配下の全 C++ ファイル
"""

import argparse
import re
import sys
from pathlib import Path

USER_ENGINE_DIR = Path(__file__).resolve().parent.parent
SRCS_DIR = USER_ENGINE_DIR / "srcs"
MAX_LINES = 2007
IGNORE_MARKER = "check-file-lines: ignore"
IGNORE_HEAD_LINES = 10
IGNORE_RE = re.compile(r"^\s*//\s*check-file-lines: ignore\b")
CXX_SUFFIXES = {".cpp", ".hpp"}


def count_lines(text: str) -> int:
    return text.count("\n") + (0 if text.endswith("\n") or not text else 1)


def has_ignore_marker(text: str) -> bool:
    return any(IGNORE_RE.match(line) for line in text.splitlines()[:IGNORE_HEAD_LINES])


def find_violations(paths: list[Path], max_lines: int = MAX_LINES) -> list[tuple[Path, int]]:
    violations = []
    for path in paths:
        text = path.read_text(encoding="utf-8")
        lines = count_lines(text)
        if lines > max_lines and not has_ignore_marker(text):
            violations.append((path, lines))
    return violations


def target_paths(arguments: list[str]) -> list[Path]:
    candidates = [Path(a).resolve() for a in arguments] if arguments else sorted(SRCS_DIR.rglob("*"))
    return [p for p in candidates if p.is_file() and p.suffix in CXX_SUFFIXES and p.is_relative_to(SRCS_DIR)]


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="*")
    parser.add_argument("--warn-only", action="store_true", help="超過を表示するだけで成功にする (pre-commit 用)")
    args = parser.parse_args(argv[1:])
    violations = find_violations(target_paths(args.files))
    for path, lines in violations:
        print(
            f"{path.relative_to(USER_ENGINE_DIR)}: {lines} 行 (上限 {MAX_LINES} 行)。"
            f"ファイルを分けてください。除外する場合は理由を添えた `{IGNORE_MARKER}` と `lint-baseline.json` の更新が"
            "必要です。基準値を上げる理由は commit message に書いてください",
            file=sys.stderr,
        )
    return 1 if violations and not args.warn_only else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
