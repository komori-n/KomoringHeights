#!/usr/bin/env python3
"""srcs/komori 内ディレクトリ間の #include 依存を srcs/komori/DEPENDENCIES に照らして検査する。

`#include "komori/..."` の行だけを正規表現で見る (構文解析・コンパイラは使わない)。

使い方:
  python3 script/check_include_layers.py [ファイル ...]   # 省略時は srcs/komori 配下の全 C++ ファイル
"""

import re
import sys
from pathlib import Path

USER_ENGINE_DIR = Path(__file__).resolve().parent.parent
KOMORI_DIR = USER_ENGINE_DIR / "srcs" / "komori"
RULES_FILE = KOMORI_DIR / "DEPENDENCIES"
CXX_SUFFIXES = {".cpp", ".hpp", ".h"}
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"komori/([^"]+)"')


def parse_rules(text: str):
    """(units, exceptions) を返す。units: unit -> 許可する unit の集合、exceptions: (file, header) の集合。"""
    units: dict[str, set[str]] = {}
    exceptions: set[tuple[str, str]] = set()
    for number, raw in enumerate(text.splitlines(), 1):
        line = raw.split("#", 1)[0].strip() if not raw.lstrip().startswith("except") else raw.strip()
        if not line or raw.lstrip().startswith("#"):
            continue
        if line.startswith("unit "):
            name, _, allowed = line[5:].partition(":")
            units[name.strip()] = set(allowed.split())
        elif line.startswith("except "):
            body = line[7:].partition(":")[0]
            file, sep, header = body.partition("->")
            if not sep:
                raise ValueError(f"DEPENDENCIES:{number}: except の書式が不正です: {raw}")
            exceptions.add((file.strip(), header.strip().removeprefix("komori/")))
        else:
            raise ValueError(f"DEPENDENCIES:{number}: 解釈できない行です: {raw}")
    for name, allowed in units.items():
        for target in allowed - units.keys():
            raise ValueError(f"DEPENDENCIES: unit {name} の許可先 {target} が unit として未定義です")
    return units, exceptions


def unit_of(rel: str, units) -> str | None:
    best = None
    for name in units:
        if rel.startswith(name + "/") and (best is None or len(name) > len(best)):
            best = name
    return best


def check_file(rel: str, text: str, units, exceptions) -> list[str]:
    own = unit_of(rel, units)
    if own is None:
        return [f"{rel}: どの unit にも属しません (DEPENDENCIES に unit を追加してください)"]
    problems = []
    for number, line in enumerate(text.splitlines(), 1):
        match = INCLUDE_RE.match(line)
        if not match:
            continue
        header = match.group(1)
        target = unit_of(header, units)
        if target is None:
            problems.append(f"{rel}:{number}: komori/{header} はどの unit にも属しません")
        elif target != own and target not in units[own] and (rel, header) not in exceptions:
            problems.append(
                f"{rel}:{number}: {own} は {target} を include できません (komori/{header}); 許可先: {sorted(units[own])}"
            )
    return problems


def target_files(arguments: list[str]) -> list[Path]:
    candidates = [Path(a).resolve() for a in arguments] if arguments else sorted(KOMORI_DIR.rglob("*"))
    return [p for p in candidates if p.is_file() and p.suffix in CXX_SUFFIXES and p.is_relative_to(KOMORI_DIR)]


def main(argv: list[str]) -> int:
    units, exceptions = parse_rules(RULES_FILE.read_text(encoding="utf-8"))
    problems = []
    for path in target_files(argv):
        rel = path.relative_to(KOMORI_DIR).as_posix()
        problems += check_file(rel, path.read_text(encoding="utf-8"), units, exceptions)
    for p in problems:
        print(p)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
