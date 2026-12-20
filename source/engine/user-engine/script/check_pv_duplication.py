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
STRING_LITERAL_RE = re.compile(r'"(?:[^"\\]|\\.)*"')
FUNCTION_HEAD_RE = re.compile(r"^[A-Za-z][^;(]*?\b(?:\w+::)*(\w+)\(")


@dataclass(frozen=True)
class Item:
    """kind: matches=一致の数、names=現れる名前の数、functions=本体が一致を含む関数の数、identifiers=一致した識別子の種類、
    calls_per_name=名前ごとの呼び出しの数の最大 (`X::名前(` の定義は数えない)、text_matches=行をまたぐ一致の数。identifiers は文字列リテラルの中を数えない
    (出力の key は名前でない)。"""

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
        names=("NeedsVirtualCaptureCheck", "ReturnedCaptureCanBeInvalid", "ClassifyDropInvalidity"),
        limit=1,
        goal="1",
    ),
    Item(
        "static_invalid_condition",
        "静的な無効合の条件 (距離 2 の cross-point 候補を仮想捕獲で比べる式) を書く箇所 "
        "(証明書の記録からも `ClassifyDropInvalidity` を呼ぶ)",
        ("**/*",),
        "matches",
        pattern=r"==\s*2\s*&&\s*(?:\w+\.)?(?:cross_point|MayNeedCrossPointCheck)\b",
        limit=1,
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
        "engine_post_construction_checks",
        "engine 層で構築した手順を `ValidatePvSuffix` で直に検証する箇所 "
        "(`HandleFinalizedChild` は局所の関数を使う。残るのは fixture の結果の出力 1 つ)",
        ("search/engine/*.cpp",),
        "matches",
        pattern=r"ValidatePvSuffix\(n, \*suffix, &",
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
        limit=1,
        goal="段の表 1 つ",
    ),
    Item(
        "display_only_short_candidates_calls",
        "`SearchDisplayOnlyShortCandidates` の呼び出し",
        ("**/*.cpp",),
        "matches",
        pattern=r"(?<![\w:])SearchDisplayOnlyShortCandidates\(",
        limit=1,
        goal="段の表 1 つ",
    ),
    Item(
        "display_stage_calls",
        "表示の仕上げの段の関数ごとの呼び出しの数の最大 (`FinishDisplay` の外から呼ぶと増える)",
        ("**/*.cpp",),
        "calls_per_name",
        names=(
            "FinalizeRestoringDisplay",
            "SearchRetSqForcedRootDisplay",
            "ComposePartialInterpositionDisplay",
            "SearchDisplayOnlyShortCandidates",
            "TryLengthFirstPv",
        ),
        limit=1,
        goal="1",
    ),
    Item(
        "exit_reason_literals",
        "手順構築の終了の理由を文字列で代入する箇所 (`PvExitReason` を使わない)",
        ("**/*.cpp",),
        "matches",
        pattern=r"\bexit_reason\s*=\s*\"",
        limit=0,
        goal="0",
    ),
    Item(
        "and_response_classification",
        "`MarkInvalidInterpositions` の呼び出し (応手の分類の 3 手順は `ClassifyAndResponses` を使う。"
        "間に別の処理が入る箇所だけが直接呼ぶ)",
        ("**/*.cpp",),
        "matches",
        pattern=r"(?<![\w:])MarkInvalidInterpositions\(",
        limit=6,
        goal="`ClassifyAndResponses` 1 つと間に処理が入る箇所",
    ),
    Item(
        "independent_probe_cores",
        "補正局面の証明を読むために通常 TT の上に別の探索本体を作る箇所 (`ReadWithIndependentCore` を使う)",
        ("**/*.cpp",),
        "matches",
        pattern=r"MakeProbeCore\(core_\.Tt\(\)",
        limit=1,
        goal="`ReadWithIndependentCore` 1 つ",
    ),
    Item(
        "strict_valid_pv_pairs",
        "`ValidatePvSuffix` と `IsStrictPvTerminal` を並べて書く箇所 (`IsStrictValidPv` を使う)",
        ("**/*",),
        "text_matches",
        pattern=r"ValidatePvSuffix\([^;{}]*?nullptr\)\s*(?:&&|\|\|)\s*!?IsStrictPvTerminal\(",
        limit=1,
        goal="`IsStrictValidPv` 1 つ",
    ),
    Item(
        "manual_hand_steal",
        "持駒を `steal_hand` で取り上げて手で戻す箇所 (`StealHandScoped` を使う。"
        "`script/exact_memo_probe.cpp` の写しである厳密探索器だけが残る)",
        ("search/**/*",),
        "matches",
        pattern=r"\.steal_hand\(",
        limit=1,
        goal="厳密探索器の写し 1 箇所",
    ),
    Item(
        "limit_hit_names",
        "上限に達したことを表す `*limit_hit*` の名前の種類 (`PvStopReasons` の理由で表す)",
        ("**/*",),
        "identifiers",
        pattern=r"\b\w*limit_hit\w*\b",
        limit=0,
        goal="停止理由の型 1 つ",
    ),
    Item(
        "retsq_solver_outcome_calls",
        "構築と engine が返却則の solver の `Cutoffs()` と `Exhausted()` を直に呼ぶ箇所 (結果は `RetSqOracle` の `RetSqAnswer` で読む)",
        ("search/construct/**/*", "search/engine/**/*"),
        "matches",
        pattern=r"\b(?:\w*solver|oracle)(?:\.|->)(?:Cutoffs|Exhausted)\(\)",
        limit=0,
        goal="0",
    ),
    Item(
        "retsq_solver_makers",
        "構築と engine が返却則の solver を `RetSqOracle` を介さず作る箇所",
        ("search/construct/**/*", "search/engine/**/*"),
        "matches",
        pattern=r"\bcore\w*(?:\.|->)MakeMemoExactSolver\(",
        limit=1,
        goal="1 (`RetSqOracle` の構築)",
    ),
    Item(
        "retsq_node_rollback_sites",
        "構築と engine が node 数を monitor へ戻す箇所 (返却則の読みの戻しは `retsq_oracle.hpp` の 1 箇所。残りは短縮の確認の巻き戻し 1)",
        ("search/construct/**/*", "search/engine/**/*"),
        "matches",
        pattern=r"\bAddRolledBack\(",
        limit=2,
        goal="2",
    ),
)


def source_files(root: Path, globs: tuple[str, ...]) -> list[Path]:
    found = {p for g in globs for p in root.glob(g) if p.is_file() and p.suffix in CXX_SUFFIXES}
    return sorted(found)


def count_item(item: Item, root: Path) -> tuple[int, list[str]]:
    """(数, 場所の一覧) を返す。場所は `相対パス:行` に数えた対象を添える。"""
    pattern = re.compile(item.pattern) if item.pattern else None
    names_re = re.compile(r"\b(" + "|".join(item.names) + r")\(") if item.names else None
    calls_re = re.compile(r"(?<![\w:])(" + "|".join(item.names) + r")\(") if item.names else None
    calls: dict[str, list[str]] = {}
    hits: dict[str, str] = {}
    for path in source_files(root, item.globs):
        rel = path.relative_to(root).as_posix()
        text = path.read_text(encoding="utf-8", errors="replace")
        if item.kind == "text_matches":
            for match in pattern.finditer(text):
                where = f"{rel}:{text.count(chr(10), 0, match.start()) + 1}"
                hits[f"{where}#{len(hits)}"] = where
            continue
        function = None
        for number, line in enumerate(text.splitlines(), 1):
            head = FUNCTION_HEAD_RE.match(line)
            if head:
                function = head.group(1)
            where = f"{rel}:{number}"
            if item.kind == "names":
                for name in names_re.findall(line):
                    hits.setdefault(name, where)
            elif item.kind == "identifiers":
                for name in pattern.findall(STRING_LITERAL_RE.sub('""', line)):
                    hits.setdefault(name, where)
            elif item.kind == "functions":
                if pattern.search(line) and not head and function and function not in item.exclude_functions:
                    hits.setdefault(function, where)
            elif item.kind == "calls_per_name":
                for name in calls_re.findall(line):
                    calls.setdefault(name, []).append(where)
            elif item.kind == "matches":
                for _ in pattern.finditer(line):
                    hits[f"{where}#{len(hits)}"] = where
            else:
                raise ValueError(f"{item.key}: 不明な kind です: {item.kind}")
    if item.kind in ("matches", "text_matches"):
        return len(hits), sorted(set(hits.values()), key=_location_key)
    if item.kind == "calls_per_name":
        located = [f"{where} {name}" for name, wheres in calls.items() for where in wheres]
        return max((len(w) for w in calls.values()), default=0), sorted(located, key=_location_key)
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
