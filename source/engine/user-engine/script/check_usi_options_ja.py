#!/usr/bin/env python3
"""エンジンの `usi` 出力と将棋所用 `_ja.txt` のキーが一致することを検査する。

`_ja.txt` のキーはオプション名と combo の `var` 名で、エンジンの `usi` 出力が正本である。
追加・改名・削除でキーがずれると、将棋所では訳が黙って効かなくなるため、過不足を検出する。
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

USER_ENGINE_DIR = Path(__file__).resolve().parent.parent
DEFAULT_JA_FILE = USER_ENGINE_DIR / "docs" / "usi_options_ja.txt"
OPTION_LINE = re.compile(r"^option name (\S+) type (\S+)(.*)$")
VAR_VALUE = re.compile(r"\bvar (\S+)")


def engine_keys(usi_output: str) -> set[str]:
    """`usi` 出力のオプション名と combo の var 名を返す。"""
    keys: set[str] = set()
    for line in usi_output.splitlines():
        match = OPTION_LINE.match(line.strip())
        if match is None:
            continue
        keys.add(match.group(1))
        if match.group(2) == "combo":
            keys.update(VAR_VALUE.findall(match.group(3)))
    return keys


def read_usi_output(engine: Path) -> str:
    return subprocess.run(
        [str(engine)], input="usi\nquit\n", capture_output=True, text=True, check=True, timeout=60
    ).stdout


def parse_ja_file(data: bytes) -> tuple[dict[str, str], list[str]]:
    """`_ja.txt` を読み、キーと訳の対応と書式の問題を返す。

    将棋所の書式は、1行に「名前」と「日本語」を半角スペースまたはタブで区切り、`#` 始まりをコメントとする。
    文字コードは UTF-8（BOMなし）にする。訳に空白があると区切りが曖昧になるので禁止する。
    """
    problems: list[str] = []
    if data.startswith(b"\xef\xbb\xbf"):
        problems.append("BOM付きUTF-8は不可")
    if b"\r" in data:
        problems.append("CRを含む(LFのみにする)")
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as e:
        return {}, [f"UTF-8として読めない: {e}"]
    table: dict[str, str] = {}
    for number, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        parts = re.split(r"[ \t]+", line.strip())
        if len(parts) != 2:
            problems.append(f"{number}行目: 「名前 日本語」の2要素でない(訳に空白は不可): {line!r}")
            continue
        key, ja = parts
        if key in table:
            problems.append(f"{number}行目: キー {key} が重複している")
        table[key] = ja
    return table, problems


def check(engine_keys_: set[str], ja_data: bytes) -> list[str]:
    table, problems = parse_ja_file(ja_data)
    for key in sorted(engine_keys_ - table.keys()):
        problems.append(f"訳が無い: {key}")
    for key in sorted(table.keys() - engine_keys_):
        problems.append(f"エンジンに無いキー: {key}")
    return problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", type=Path, default=USER_ENGINE_DIR.parent.parent / "kh-usi-engine")
    parser.add_argument("--ja-file", type=Path, default=DEFAULT_JA_FILE)
    args = parser.parse_args(argv)
    problems = check(engine_keys(read_usi_output(args.engine)), args.ja_file.read_bytes())
    for problem in problems:
        print(problem, file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
