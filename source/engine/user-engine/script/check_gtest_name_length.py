#!/usr/bin/env python3
"""tests/ の gtest の test 名（TEST/TEST_F/TEST_P の第 2 引数）が 60 文字以内か検査する。

名前は要点だけにし、条件の詳細は test 内の注釈に書く。既存の超過分は `lint-baseline.json` の
`long_gtest_names`（`Suite.Name` の一覧）に載せる。一覧にない超過は失敗する。一覧にあるのに超過でなくなった
（改名・削除された）項目も失敗にして、一覧が自然に縮むようにする。

使い方:
  python3 script/check_gtest_name_length.py          # 検査
  python3 script/check_gtest_name_length.py --update # 一覧を実測で書き換える
"""

import json
import re
import sys
from pathlib import Path

USER_ENGINE_DIR = Path(__file__).resolve().parent.parent
BASELINE_PATH = USER_ENGINE_DIR / "lint-baseline.json"
TESTS_DIR = USER_ENGINE_DIR / "tests"
KEY = "long_gtest_names"
MAX_LEN = 60

_TEST_RE = re.compile(r"^\s*TEST(?:_F|_P)?\(\s*(\w+)\s*,\s*(\w+)\s*\)", re.MULTILINE)


def find_long_names(text: str, max_len: int = MAX_LEN) -> list[str]:
    return [f"{s}.{n}" for s, n in _TEST_RE.findall(text) if len(n) > max_len]


def collect(tests_dir: Path = TESTS_DIR) -> list[str]:
    found: set[str] = set()
    for path in sorted(tests_dir.rglob("*.cpp")):
        found.update(find_long_names(path.read_text(encoding="utf-8")))
    return sorted(found)


def compare(found: list[str], allowed: list[str]) -> tuple[list[str], list[str]]:
    return sorted(set(found) - set(allowed)), sorted(set(allowed) - set(found))


def main(argv: list[str]) -> int:
    found = collect()
    body = json.loads(BASELINE_PATH.read_text(encoding="utf-8"))
    if argv[1:] == ["--update"]:
        body[KEY] = found
        BASELINE_PATH.write_text(json.dumps(body, indent=2) + "\n", encoding="utf-8")
        return 0
    new, stale = compare(found, body.get(KEY, []))
    if new:
        print(
            f"test 名が {MAX_LEN} 文字を超えています。要点だけの名前にし、条件は test 内の注釈に書いてください:",
            file=sys.stderr,
        )
        for name in new:
            print(f"  {name} ({len(name.split('.', 1)[1])} 文字)", file=sys.stderr)
    if stale:
        print(f"{BASELINE_PATH.name} の {KEY} から次を消してください（改名・削除済み）:", file=sys.stderr)
        for name in stale:
            print(f"  {name}", file=sys.stderr)
    return 1 if new or stale else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
