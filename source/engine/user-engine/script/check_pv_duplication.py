#!/usr/bin/env python3
"""手順構築で同じ概念を複数の箇所に書いた数を、名前と場所の表 (ITEMS) で数え、上限を超えたら落とす。

search と pv のリファクタで減らす重複を数える。上限は導入時の値で、重複を減らした task は
`limit` をその値まで下げる。数は正規表現による近似で、構文解析はしない。

使い方:
  python3 script/check_pv_duplication.py           # 上限を超えた項目があれば 1 を返す
  python3 script/check_pv_duplication.py --warn-only # 超過した項目を表示するだけ (pre-commit から呼ぶ)
  python3 script/check_pv_duplication.py --list    # 数えた場所も表示する
"""

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path

USER_ENGINE_DIR = Path(__file__).resolve().parent.parent
KOMORI_DIR = USER_ENGINE_DIR / "srcs" / "komori"
CXX_SUFFIXES = {".cpp", ".hpp", ".h"}

# 列 0 から始まり `;` で終わらない、関数の定義の先頭行。
FUNCTION_HEAD_RE = re.compile(r"^[A-Za-z][^;(]*?\b(?:\w+::)*(\w+)\(")


@dataclass(frozen=True)
class Item:
    """kind: matches=一致の数、names=現れる名前の数、functions=本体が一致を含む関数の数、identifiers=一致した識別子の種類。"""

    key: str
    title: str
    globs: tuple[str, ...]
    kind: str
    pattern: str = ""
    names: tuple[str, ...] = ()
    exclude_functions: tuple[str, ...] = ()
    limit: int = 0
    goal: str = ""


ITEMS = (
    Item(
        "interposition_slack_literal",
        "無駄合のしきい値の `+ 3` 直書き (`kRedundantInterpositionLengthSlack` を使わない)",
        ("search/pv/**/*",),
        "matches",
        pattern=r"\+ 3\b(?!\s*\*)",
        limit=0,
        goal="0",
    ),
    Item(
        "returned_mate_readers",
        "返却局面の詰みを読む入口",
        ("**/*",),
        "names",
        names=(
            "VirtualBlockerCaptureMateVariantLen",
            "VirtualBlockerCaptureMateLen",
            "HasCaptureFreeMateAfter",
            "HasAnyCaptureFreeMateAfter",
            "MemoRefutesCapturedMate",
            "MemoConfirmsReturnedProof",
            "HasVirtualCaptureFreeMateAfter",
            "MemoReturnedMateLen",
            "MemoReturnedMateExceeds",
            "ReadFixedInterpositionCapture",
            "HasMateWithin",
            "HasReturnedCaptureTreeTerminal",
            "ReadReturnedMate",
        ),
        limit=1,
        goal="`pv/rule` の窓口 1 つ",
    ),
    Item(
        "static_invalid_interposition",
        "静的な無効合の条件",
        ("**/*",),
        "names",
        names=("NeedsVirtualCaptureCheck", "ReturnedCaptureCanBeInvalid"),
        limit=2,
        goal="1",
    ),
    Item(
        "engine_pv_flows",
        "engine 層で手順構築の流れを持つ関数 (`ConstructPv` を呼ぶ関数。`ImproveRootPv` は除く)",
        ("search/engine/*.cpp",),
        "functions",
        pattern=r"\.ConstructPv\(",
        exclude_functions=("ImproveRootPv",),
        limit=1,
        goal="1",
    ),
    Item(
        "resolve_mate_or_and_common",
        "ResolveMate の OR と AND の共通処理 (失敗メモを引く関数)",
        ("search/construct/resolve/resolve_mate.cpp",),
        "functions",
        pattern=r"(?<![\w:])FindResolveFailure\(",
        limit=1,
        goal="1",
    ),
    Item(
        "shorten_write_undo_manual",
        "`ShortenWriteUndo` を手で組み立てる箇所",
        ("search/construct/shorten/shorten_stage.cpp",),
        "matches",
        pattern=r"\bShortenWriteUndo(?:\s+\w+)?\{",
        limit=0,
        goal="0",
    ),
    Item(
        "finalize_restoring_display_calls",
        "`FinalizeRestoringDisplay` の呼び出し",
        ("**/*.cpp",),
        "matches",
        pattern=r"(?<![\w:])FinalizeRestoringDisplay\(",
        limit=3,
        goal="段の表 1 つ",
    ),
    Item(
        "display_only_short_candidates_calls",
        "`SearchDisplayOnlyShortCandidates` の呼び出し",
        ("**/*.cpp",),
        "matches",
        pattern=r"(?<![\w:])SearchDisplayOnlyShortCandidates\(",
        limit=4,
        goal="段の表 1 つ",
    ),
    Item(
        "limit_hit_names",
        "上限に達したことを表す `*limit_hit*` の名前の種類",
        ("**/*",),
        "identifiers",
        pattern=r"\b\w*limit_hit\w*\b",
        limit=24,
        goal="停止理由の型 1 つ",
    ),
)


def source_files(root: Path, globs: tuple[str, ...]) -> list[Path]:
    found = {p for g in globs for p in root.glob(g) if p.is_file() and p.suffix in CXX_SUFFIXES}
    return sorted(found)


def count_item(item: Item, root: Path) -> tuple[int, list[str]]:
    """(数, 場所の一覧) を返す。場所は `相対パス:行` に数えた対象を添える。"""
    pattern = re.compile(item.pattern) if item.pattern else None
    names_re = re.compile(r"\b(" + "|".join(item.names) + r")\(") if item.names else None
    hits: dict[str, str] = {}
    for path in source_files(root, item.globs):
        rel = path.relative_to(root).as_posix()
        function = None
        for number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            head = FUNCTION_HEAD_RE.match(line)
            if head:
                function = head.group(1)
            where = f"{rel}:{number}"
            if item.kind == "names":
                for name in names_re.findall(line):
                    hits.setdefault(name, where)
            elif item.kind == "identifiers":
                for name in pattern.findall(line):
                    hits.setdefault(name, where)
            elif item.kind == "functions":
                if pattern.search(line) and not head and function and function not in item.exclude_functions:
                    hits.setdefault(function, where)
            elif item.kind == "matches":
                for _ in pattern.finditer(line):
                    hits[f"{where}#{len(hits)}"] = where
            else:
                raise ValueError(f"{item.key}: 不明な kind です: {item.kind}")
    if item.kind == "matches":
        return len(hits), sorted(set(hits.values()), key=_location_key)
    return len(hits), [f"{where} {name}" for name, where in sorted(hits.items(), key=lambda kv: _location_key(kv[1]))]


def _location_key(where: str):
    path, _, line = where.partition(" ")[0].rpartition(":")
    return path, int(line)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--list", action="store_true", help="数えた場所も表示する")
    parser.add_argument("--root", type=Path, default=KOMORI_DIR, help=argparse.SUPPRESS)
    parser.add_argument("--warn-only", action="store_true", help="超過を表示するだけで成功にする (pre-commit 用)")
    args = parser.parse_args(argv)
    failed = False
    for item in ITEMS:
        count, locations = count_item(item, args.root)
        status = "NG" if count > item.limit else "ok"
        failed |= count > item.limit
        if args.warn_only and count <= item.limit:
            continue
        print(f"{status} {item.key}: {count} (上限 {item.limit}、目標 {item.goal}) {item.title}")
        if count < item.limit:
            print(f"   上限を {count} に下げられます (script/check_pv_duplication.py の ITEMS)")
        if args.list or count > item.limit:
            for where in locations:
                print(f"   {where}")
    if failed:
        print("重複の数が上限を超えました。既存の部品を使うか、増やす理由を報告に書いて上限を見直してください。")
    return 1 if failed and not args.warn_only else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
