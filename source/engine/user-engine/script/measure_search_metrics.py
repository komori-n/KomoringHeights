#!/usr/bin/env python3
"""`srcs/komori/search` 以下のリファクタ指標を測る(search と pv のリファクタで共通に使う)。

測るもの:
  1. ファイルごとの行数(全行と、空行・コメントだけの行を除いた行)
  2. 関数ごとの認知的複雑度・行数・文の数・分岐の数・引数の数・ローカル変数の数
     (clang-tidy の readability-function-cognitive-complexity と readability-function-size を、しきい値 0 で実行)
  3. クラスごとのメンバ変数の数と、クラス内で宣言したメンバ関数の数(clang-query)
  4. include の数(直接・推移)と、ディレクトリ間の依存の向き
  5. 名前付きの定数(`constexpr ... kXxx`)の数と、そのうち上限を表す名前の数
  6. 関数の大きさと複雑度の lint を外す `NOLINT` の数、`check-file-lines: ignore` の数、`DiagStream` の出現数

使い方(repo ルートで):
  python3 source/engine/user-engine/script/measure_search_metrics.py --out out/metrics
  python3 source/engine/user-engine/script/measure_search_metrics.py --out <dir> \\
      --compare out/metrics-base/metrics.json \\
      --targets source/engine/user-engine/script/targets.json
  python3 source/engine/user-engine/script/measure_search_metrics.py --check-baseline fast
  python3 source/engine/user-engine/script/measure_search_metrics.py --check-baseline full
  python3 source/engine/user-engine/script/measure_search_metrics.py --update-baseline

出力は `<out>/metrics.json`(全件)と `<out>/metrics.md`(要約の表)。`--compare` は基準との差を `<out>/compare.md` に書く。
`--targets` を足すと、目標値に届いたかを `<out>/targets.md` に書く。
追跡ファイルは読むだけで、build 成果物も要らない(full 計測には clang-tidy と clang-query が要る)。
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import re
import subprocess
import sys
import tempfile
from collections import defaultdict
from pathlib import Path

from job_limit import cap_jobs
from tooling_paths import REPO_ROOT, USER_ENGINE_ROOT

ROOT = REPO_ROOT
UE = USER_ENGINE_ROOT
SRCS = UE / "srcs"
KOMORI = SRCS / "komori"
SEARCH = KOMORI / "search"
BASELINE_PATH = UE / "lint-baseline.json"
BASELINE_SECTION = "search_metrics"
FILE_FILTER = "/srcs/komori/search/"

# clang を使わずに測れ、pre-commit で検査する5指標。
FAST_BASELINE_KEYS: tuple[str, ...] = (
    "lines",
    "files_ge_1000_lines",
    "nolint_size",
    "mutual_unit_pairs",
    "core_includes_pv",
)

# `lint-baseline.json` の `search_metrics` で管理する全23指標(`targets.json` の全項目)。
FULL_BASELINE_KEYS: tuple[str, ...] = (
    "lines",
    "code_lines",
    "max_file_lines",
    "files_ge_1000_lines",
    "cognitive_max",
    "cognitive_ge_50",
    "cognitive_sum",
    "function_lines_ge_100",
    "locals_max",
    "locals_ge_20",
    "params_ge_7",
    "fields_max",
    "fields_ge_20",
    "fields_sum",
    "search_core_fields",
    "search_core_methods",
    "mutual_unit_pairs",
    "core_includes_pv",
    "includes_transitive_max",
    "includes_transitive_mean",
    "nolint_size",
    "file_lines_ignore",
    "limit_constants",
)
FLOAT_BASELINE_KEYS = {"includes_transitive_mean"}

TIDY_CONFIG = (
    "{CheckOptions: {"
    "readability-function-cognitive-complexity.Threshold: 0, "
    "readability-function-cognitive-complexity.DescribeBasicIncrements: false, "
    "readability-function-size.LineThreshold: 0, "
    "readability-function-size.StatementThreshold: 0, "
    "readability-function-size.BranchThreshold: 0, "
    "readability-function-size.ParameterThreshold: 0, "
    "readability-function-size.VariableThreshold: 0}}"
)

QUERY = f"""set bind-root false
set output diag
set traversal IgnoreUnlessSpelledInSource
match fieldDecl(isExpansionInFileMatching("{FILE_FILTER}"), hasParent(cxxRecordDecl().bind("rec"))).bind("item")
match cxxMethodDecl(isExpansionInFileMatching("{FILE_FILTER}"), unless(isImplicit()), unless(isDeleted()), unless(isDefaulted()), anyOf(hasParent(cxxRecordDecl().bind("rec")), hasParent(functionTemplateDecl(hasParent(cxxRecordDecl().bind("rec")))))).bind("item")
"""


def compile_flags(srcs: Path) -> list[str]:
    """`script/run_clang_tidy_full.py` の build_compile_commands と同じフラグ。`srcs` は NOLINT を外した写し。"""
    return [
        "-std=c++17", "-fno-exceptions", "-O2", "-fpermissive",
        "-DUNICODE", "-DNO_EXCEPTIONS", '-DTARGET_CPU="AVX2"', "-DUSER_ENGINE",
        "-DKOMORI_VISIT_HISTORY_VERIFY_SNAPSHOT", "-mavx2", "-mbmi2",
        "-isystem", f"{ROOT}/third-party/googletest/googletest/include",
        "-isystem", f"{ROOT}/third-party/googletest/googlemock/include",
        f"-I{ROOT}/third-party/saturation_arithmetic",
        f"-I{srcs}", "-isystem", f"{UE}/../..", f"-I{UE}/tests", f"-I{UE}",
    ]  # fmt: skip


def rel(path: str | Path) -> str:
    """`srcs/komori` からの相対パス。NOLINT を外した写しのパスも同じ形に直す。"""
    normalized = os.path.normpath(str(path))
    marker = "/srcs/komori/"
    return normalized[normalized.rindex(marker) + len(marker) :]


# ---------------------------------------------------------------- 行数・include・定数

INCLUDE_RE = re.compile(r'^\s*#\s*include\s+([<"])([^>"]+)[>"]', re.MULTILINE)
CONSTANT_RE = re.compile(r"^\s*(?:inline\s+|static\s+)*constexpr\s+[^=;{()]*?\b(k[A-Z]\w*)\s*(?:=|\{)", re.MULTILINE)


def count_code_lines(text: str) -> int:
    """空行と、コメントだけの行を除いた行数(ブロックコメントも除く)。"""
    count = 0
    in_block = False
    for raw in text.splitlines():
        line = raw.strip()
        if in_block:
            if "*/" in line:
                in_block = False
                line = line.split("*/", 1)[1].strip()
            else:
                continue
        if not line or line.startswith("//"):
            continue
        if line.startswith("/*"):
            if "*/" not in line:
                in_block = True
            continue
        count += 1
    return count


def unit_of(relpath: str) -> str:
    """依存の向きを見る単位。search/pv は下位ディレクトリまで分ける。"""
    parts = relpath.split("/")
    if parts[0] != "search":
        return parts[0]
    if parts[1] == "pv":
        return "search/pv/" + parts[2] if len(parts) > 3 else "search/pv"
    return "search/" + parts[1]


# 上限を表す名前の定数。名前に次の語を含む `constexpr ... kXxx` を数える。
LIMIT_CONSTANT_RE = re.compile(
    r"constexpr\s+[\w:<>, ]+?\s+k\w*(?:Limit|Budget|Max|Cap|Nodes|Calls|Reads|Bytes|Retries|Retry|Slack|Threshold)\w*\s*[={]"
)
# lint の関数の大きさと複雑度のしきい値を外す NOLINT。
NOLINT_SIZE_RE = re.compile(r"NOLINT[A-Z]*\([^)]*readability-function-(?:size|cognitive-complexity)")


def measure_files(komori_dir: Path | None = None) -> tuple[list[dict], dict]:
    komori_dir = komori_dir or KOMORI
    all_files = sorted(p for p in komori_dir.rglob("*") if p.suffix in (".hpp", ".cpp"))
    known = {str(p.relative_to(komori_dir)) for p in all_files}
    direct: dict[str, set[str]] = {}
    rows = []
    for path in all_files:
        text = path.read_text(encoding="utf-8", errors="replace")
        r = str(path.relative_to(komori_dir))
        komori_inc = set()
        other = 0
        for kind, name in INCLUDE_RE.findall(text):
            if kind == '"' and name.startswith("komori/") and name[len("komori/") :] in known:
                komori_inc.add(name[len("komori/") :])
            else:
                other += 1
        direct[r] = komori_inc
        if r.startswith("search/"):
            rows.append(
                {
                    "path": r,
                    "unit": unit_of(r),
                    "lines": text.count("\n"),
                    "code_lines": count_code_lines(text),
                    "includes_komori": len(komori_inc),
                    "includes_other": other,
                    "constants": len(CONSTANT_RE.findall(text)),
                    "limit_constants": len(LIMIT_CONSTANT_RE.findall(text)),
                    "nolint_size": len(NOLINT_SIZE_RE.findall(text)),
                    "file_lines_ignore": int("check-file-lines: ignore" in text),
                    "diag_streams": text.count("DiagStream"),
                }
            )

    def closure(start: str) -> set[str]:
        seen: set[str] = set()
        stack = list(direct.get(start, ()))
        while stack:
            cur = stack.pop()
            if cur not in seen:
                seen.add(cur)
                stack.extend(direct.get(cur, ()))
        return seen

    fan_in: dict[str, int] = defaultdict(int)
    edges: dict[str, dict[str, int]] = defaultdict(lambda: defaultdict(int))
    for src, targets in direct.items():
        for target in targets:
            fan_in[target] += 1
            if src.startswith("search/") or target.startswith("search/"):
                a, b = unit_of(src), unit_of(target)
                if a != b:
                    edges[a][b] += 1
    for row in rows:
        row["includes_transitive"] = len(closure(row["path"]))
        row["fan_in"] = fan_in.get(row["path"], 0)

    units = sorted({u for u in edges} | {v for d in edges.values() for v in d})
    reach = {u: set(edges.get(u, {})) for u in units}
    for k in units:
        for i in units:
            if k in reach[i]:
                reach[i] |= reach[k]
    mutual = sorted({tuple(sorted((a, b))) for a in units for b in reach[a] if a in reach[b] and a != b})
    include_info = {
        "unit_edges": {a: dict(sorted(b.items())) for a, b in sorted(edges.items())},
        "mutual_units": [list(pair) for pair in mutual],
    }
    return rows, include_info


# ---------------------------------------------------------------- clang-tidy / clang-query

WARN_RE = re.compile(r"^(?P<file>/[^:]+):(?P<line>\d+):(?P<col>\d+): warning: (?P<msg>.*) \[(?P<check>[\w.-]+)\]$")
NOTE_RE = re.compile(
    r"^(?P<file>/[^:]+):(?P<line>\d+):(?P<col>\d+): note: (?P<num>\d+) (?P<what>lines|statements|branches|parameters|variables)\b"
)
COG_RE = re.compile(r"^(?P<kind>function|lambda)(?: '(?P<name>.*)')? has cognitive complexity of (?P<num>\d+)")
SIZE_RE = re.compile(r"^function '(?P<name>.*)' exceeds recommended size/complexity thresholds")
BIND_RE = re.compile(r'^(?P<file>/[^:]+):(?P<line>\d+):(?P<col>\d+): note: "(?P<bind>rec|item)" binds here$')
SNIPPET_RE = re.compile(r"^\s*\d+ \| (?P<src>.*)$")
RECORD_NAME_RE = re.compile(r"\b(?:class|struct|union)\s+(?:alignas\([^)]*\)\s+)?(?:\[\[[^\]]*\]\]\s+)?(\w+)?")
MATCH_COUNT_RE = re.compile(r"^(\d+) match(es)?\.$")


def run_tidy(unit: Path, srcs: Path) -> str:
    cmd = [
        "clang-tidy", str(unit),
        "-checks=-*,readability-function-cognitive-complexity,readability-function-size",
        f"-config={TIDY_CONFIG}", f"-header-filter={FILE_FILTER}", "--",
    ] + compile_flags(srcs)  # fmt: skip
    return subprocess.run(cmd, cwd=UE, capture_output=True, text=True, check=False).stdout


def run_query(unit: Path, query_file: Path, srcs: Path) -> str:
    cmd = ["clang-query", "-f", str(query_file), str(unit), "--"] + compile_flags(srcs)
    return subprocess.run(cmd, cwd=UE, capture_output=True, text=True, check=False).stdout


def copy_without_nolint(workdir: Path) -> Path:
    """NOLINT で抑えた関数も測るため、NOLINT を無効な綴りに替えた `srcs` の写しを作る(行番号は変わらない)。"""
    shadow = workdir / "srcs"
    for path in SRCS.rglob("*"):
        if path.suffix not in (".hpp", ".cpp", ".h"):
            continue
        target = shadow / path.relative_to(SRCS)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(
            path.read_text(encoding="utf-8", errors="replace").replace("NOLINT", "N0LINT"), encoding="utf-8"
        )
    return shadow


def parse_tidy(output: str, functions: dict) -> int:
    errors = 0
    current = None
    for line in output.splitlines():
        if ": error:" in line:
            errors += 1
        m = WARN_RE.match(line)
        if m:
            current = None
            if FILE_FILTER not in m["file"]:
                continue
            key = (rel(m["file"]), int(m["line"]), int(m["col"]))
            entry = functions.setdefault(key, {"file": key[0], "line": key[1], "name": None})
            if m["check"] == "readability-function-cognitive-complexity":
                c = COG_RE.match(m["msg"])
                if c:
                    entry["cognitive"] = int(c["num"])
                    entry["name"] = entry["name"] or c["name"] or "(lambda)"
            elif m["check"] == "readability-function-size":
                s = SIZE_RE.match(m["msg"])
                if s:
                    entry["name"] = s["name"]
                    current = entry
            continue
        n = NOTE_RE.match(line)
        if n and current is not None:
            current[n["what"]] = int(n["num"])
    return errors


def parse_query(output: str, fields: dict, methods: dict, records: dict) -> None:
    """query の 1 本目が field、2 本目が method。`N matches.` の行で切り替わる。"""
    targets = [fields, methods]
    index = 0
    rec = None
    want_name_for = None
    for line in output.splitlines():
        if MATCH_COUNT_RE.match(line):
            index += 1
            continue
        m = BIND_RE.match(line)
        if m:
            loc = (rel(m["file"]), int(m["line"]), int(m["col"]))
            if m["bind"] == "rec":
                rec = loc
                want_name_for = loc if loc not in records else None
            elif rec is not None and index < len(targets):
                targets[index].setdefault(rec, set()).add(loc)
            continue
        if want_name_for is not None:
            s = SNIPPET_RE.match(line)
            if s:
                name = RECORD_NAME_RE.search(s["src"])
                records[want_name_for] = name.group(1) if name and name.group(1) else "(anonymous)"
                want_name_for = None


def measure_clang(jobs: int, workdir: Path) -> tuple[list[dict], list[dict], int]:
    shadow = copy_without_nolint(workdir)
    units = sorted(shadow.rglob("*.cpp"))
    # どの .cpp からも読まれないヘッダも測るため、search の全ヘッダを読む翻訳単位を足す。
    stub = workdir / "all_search_headers.cpp"
    stub.write_text(
        "".join(f'#include "{p.relative_to(SRCS)}"\n' for p in sorted(SEARCH.rglob("*.hpp"))), encoding="utf-8"
    )
    units.append(stub)
    query_file = workdir / "query.txt"
    query_file.write_text(QUERY, encoding="utf-8")

    functions: dict = {}
    fields: dict = {}
    methods: dict = {}
    records: dict = {}
    errors = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        tidy = [pool.submit(run_tidy, u, shadow) for u in units]
        query = [pool.submit(run_query, u, query_file, shadow) for u in units]
        for fut in tidy:
            errors += parse_tidy(fut.result(), functions)
        for fut in query:
            parse_query(fut.result(), fields, methods, records)

    function_rows = sorted(functions.values(), key=lambda f: (f["file"], f["line"]))
    for row in function_rows:
        for key in ("cognitive", "lines", "statements", "branches", "parameters", "variables"):
            row.setdefault(key, 0)
    record_rows = []
    for loc in sorted(set(fields) | set(methods)):
        record_rows.append(
            {
                "file": loc[0],
                "line": loc[1],
                "name": records.get(loc, "(unknown)"),
                "fields": len(fields.get(loc, ())),
                "methods": len(methods.get(loc, ())),
            }
        )
    return function_rows, record_rows, errors


# ---------------------------------------------------------------- 要約と基準値比較


def summarize_files_only(files: list[dict], include_info: dict) -> dict:
    def at_least(rows: list[dict], key: str, threshold: int) -> int:
        return sum(1 for r in rows if r[key] >= threshold)

    by_unit: dict[str, dict[str, int]] = defaultdict(lambda: {"files": 0, "lines": 0, "code_lines": 0})
    for f in files:
        u = by_unit[f["unit"]]
        u["files"] += 1
        u["lines"] += f["lines"]
        u["code_lines"] += f["code_lines"]
    return {
        "files": len(files),
        "lines": sum(f["lines"] for f in files),
        "code_lines": sum(f["code_lines"] for f in files),
        "lines_by_unit": dict(sorted(by_unit.items())),
        "files_ge_1000_lines": at_least(files, "lines", 1000),
        "max_file_lines": max((f["lines"] for f in files), default=0),
        "includes_komori_sum": sum(f["includes_komori"] for f in files),
        "includes_other_sum": sum(f["includes_other"] for f in files),
        "includes_transitive_max": max((f["includes_transitive"] for f in files), default=0),
        "includes_transitive_mean": (
            round(sum(f["includes_transitive"] for f in files) / len(files), 1) if files else 0.0
        ),
        "mutual_unit_pairs": len(include_info["mutual_units"]),
        "constants": sum(f["constants"] for f in files),
        "limit_constants": sum(f["limit_constants"] for f in files),
        "nolint_size": sum(f["nolint_size"] for f in files),
        "file_lines_ignore": sum(f["file_lines_ignore"] for f in files),
        "diag_streams": sum(f["diag_streams"] for f in files),
        "core_includes_pv": sum(
            n for unit, n in include_info["unit_edges"].get("search/core", {}).items() if unit.startswith("search/pv")
        ),
    }


def summarize(files: list[dict], functions: list[dict], records: list[dict], include_info: dict) -> dict:
    def at_least(rows: list[dict], key: str, threshold: int) -> int:
        return sum(1 for r in rows if r[key] >= threshold)

    file_summary = summarize_files_only(files, include_info)
    search_core = next((r for r in records if r["name"] == "SearchCore"), {"fields": 0, "methods": 0})
    session = next((r for r in records if r["name"] == "PvConstructionSession"), {"fields": 0, "methods": 0})
    return {
        "files": file_summary["files"],
        "lines": file_summary["lines"],
        "code_lines": file_summary["code_lines"],
        "lines_by_unit": file_summary["lines_by_unit"],
        "files_ge_1000_lines": file_summary["files_ge_1000_lines"],
        "max_file_lines": file_summary["max_file_lines"],
        "functions": len(functions),
        "cognitive_sum": sum(f["cognitive"] for f in functions),
        "cognitive_max": max((f["cognitive"] for f in functions), default=0),
        "cognitive_ge_25": at_least(functions, "cognitive", 25),
        "cognitive_ge_50": at_least(functions, "cognitive", 50),
        "cognitive_ge_100": at_least(functions, "cognitive", 100),
        "function_lines_ge_100": at_least(functions, "lines", 100),
        "locals_max": max((f["variables"] for f in functions), default=0),
        "locals_ge_10": at_least(functions, "variables", 10),
        "locals_ge_20": at_least(functions, "variables", 20),
        "params_ge_7": at_least(functions, "parameters", 7),
        "records": len(records),
        "fields_sum": sum(r["fields"] for r in records),
        "fields_max": max((r["fields"] for r in records), default=0),
        "fields_ge_20": at_least(records, "fields", 20),
        "fields_ge_40": at_least(records, "fields", 40),
        "search_core_fields": search_core["fields"],
        "search_core_methods": search_core["methods"],
        "pv_construction_session_fields": session["fields"],
        "includes_komori_sum": file_summary["includes_komori_sum"],
        "includes_other_sum": file_summary["includes_other_sum"],
        "includes_transitive_max": file_summary["includes_transitive_max"],
        "includes_transitive_mean": file_summary["includes_transitive_mean"],
        "mutual_unit_pairs": file_summary["mutual_unit_pairs"],
        "constants": file_summary["constants"],
        "limit_constants": file_summary["limit_constants"],
        "nolint_size": file_summary["nolint_size"],
        "file_lines_ignore": file_summary["file_lines_ignore"],
        "diag_streams": file_summary["diag_streams"],
        "core_includes_pv": file_summary["core_includes_pv"],
    }


def load_metrics_baseline(path: Path | None = None) -> dict[str, int | float]:
    """`lint-baseline.json` の `search_metrics` を読み、キーと型を検証して返す。"""
    path = path or BASELINE_PATH
    data = json.loads(path.read_text(encoding="utf-8"))
    metrics = data.get(BASELINE_SECTION) if isinstance(data, dict) else None
    if not isinstance(metrics, dict):
        raise ValueError(f"{path.name}: '{BASELINE_SECTION}' のオブジェクトがありません")
    unknown = sorted(set(metrics) - set(FULL_BASELINE_KEYS))
    missing = [k for k in FULL_BASELINE_KEYS if k not in metrics]
    if unknown or missing:
        raise ValueError(f"{path.name}: {BASELINE_SECTION} の種類が合いません (不明: {unknown}, 不足: {missing})")
    bad = []
    for k, v in metrics.items():
        if isinstance(v, bool):
            bad.append(k)
        elif k in FLOAT_BASELINE_KEYS:
            if not isinstance(v, (int, float)) or v < 0:
                bad.append(k)
        else:
            if not isinstance(v, int) or v < 0:
                bad.append(k)
    if bad:
        raise ValueError(f"{path.name}: {BASELINE_SECTION} に不正な値があります: {bad}")
    return dict(metrics)


def write_metrics_baseline(metrics: dict[str, int | float], path: Path | None = None) -> None:
    """`lint-baseline.json` の既存キーを保ちつつ `search_metrics` だけを更新する。"""
    path = path or BASELINE_PATH
    body = json.loads(path.read_text(encoding="utf-8")) if path.exists() else {}
    body[BASELINE_SECTION] = {k: metrics[k] for k in FULL_BASELINE_KEYS}
    path.write_text(json.dumps(body, indent=2) + "\n", encoding="utf-8")


def compare_baseline(
    measured: dict[str, int | float], baseline: dict[str, int | float], keys: tuple[str, ...]
) -> tuple[list[str], list[str]]:
    """(増加の違反, 減少の案内) を返す。"""
    errors: list[str] = []
    notices: list[str] = []
    for key in keys:
        cur = measured[key]
        base = baseline[key]
        if cur > base:
            errors.append(f"{key}: {cur} (基準値 {base})")
        elif cur < base:
            notices.append(f"{key}: {cur} (基準値 {base})")
    return errors, notices


def table(headers: list[str], rows: list[list]) -> str:
    out = ["| " + " | ".join(headers) + " |", "| " + " | ".join("---" for _ in headers) + " |"]
    out += ["| " + " | ".join(str(c) for c in row) + " |" for row in rows]
    return "\n".join(out) + "\n"


def render(data: dict, top: int) -> str:
    s = data["summary"]
    files, functions, records = data["files"], data["functions"], data["records"]
    md = [f"# search の指標(HEAD `{data['head']}`)\n"]
    md.append("## 要約\n")
    md.append(table(["指標", "値"], [[k, v] for k, v in s.items() if not isinstance(v, dict)]))
    md.append("## ディレクトリごとの行数\n")
    md.append(
        table(
            ["ディレクトリ", "ファイル数", "行数", "コード行"],
            [[u, v["files"], v["lines"], v["code_lines"]] for u, v in s["lines_by_unit"].items()],
        )
    )
    md.append("## ファイルごとの行数と include(行数順)\n")
    md.append(
        table(
            ["ファイル", "行数", "コード行", "komori include", "他の include", "推移 include", "被 include", "定数"],
            [
                [f["path"], f["lines"], f["code_lines"], f["includes_komori"], f["includes_other"],
                 f["includes_transitive"], f["fan_in"], f["constants"]]
                for f in sorted(files, key=lambda f: -f["lines"])
            ],
        )
    )  # fmt: skip
    md.append(f"## 認知的複雑度の上位 {top}\n")
    md.append(
        table(
            ["関数", "場所", "複雑度", "行数", "ローカル変数", "引数"],
            [
                [f["name"], f"{f['file']}:{f['line']}", f["cognitive"], f["lines"], f["variables"], f["parameters"]]
                for f in sorted(functions, key=lambda f: -f["cognitive"])[:top]
            ],
        )
    )
    md.append(f"## ローカル変数の数の上位 {top}\n")
    md.append(
        table(
            ["関数", "場所", "ローカル変数", "複雑度", "行数"],
            [
                [f["name"], f"{f['file']}:{f['line']}", f["variables"], f["cognitive"], f["lines"]]
                for f in sorted(functions, key=lambda f: -f["variables"])[:top]
            ],
        )
    )
    md.append(f"## メンバ変数の数の上位 {top}\n")
    md.append(
        table(
            ["クラス", "場所", "メンバ変数", "メンバ関数"],
            [
                [r["name"], f"{r['file']}:{r['line']}", r["fields"], r["methods"]]
                for r in sorted(records, key=lambda r: -r["fields"])[:top]
            ],
        )
    )
    md.append("## ディレクトリ間の include(行が include する側、数は include 文の本数)\n")
    edges = data["includes"]["unit_edges"]
    md.append(
        table(
            ["include する側", "include される側(本数)"],
            [[a, ", ".join(f"{b}({n})" for b, n in targets.items())] for a, targets in edges.items()],
        )
    )
    md.append("## 互いに(推移的に)依存するディレクトリの組\n")
    mutual = data["includes"]["mutual_units"]
    md.append("\n".join(f"- {a} ⇄ {b}" for a, b in mutual) + "\n" if mutual else "なし\n")
    return "\n".join(md)


def render_compare(base: dict, cur: dict) -> str:
    rows = []
    for key, value in cur["summary"].items():
        if isinstance(value, dict):
            continue
        before = base["summary"].get(key)
        diff = (
            round(value - before, 1)
            if isinstance(before, float) or isinstance(value, float)
            else (value - before if isinstance(before, int) else "")
        )
        rows.append([key, before, value, diff])
    md = [f"# 指標の比較(基準 `{base['head']}` → 現在 `{cur['head']}`)\n", table(["指標", "基準", "現在", "差"], rows)]
    return "\n".join(md)


def render_targets(targets: dict, base: dict | None, cur: dict) -> tuple[str, int]:
    rows = []
    unmet = 0
    for key, limit in targets.items():
        value = cur["summary"].get(key)
        met = isinstance(value, (int, float)) and value <= limit
        unmet += 0 if met else 1
        before = base["summary"].get(key, "") if base else ""
        rows.append([key, before, value, limit, "達成" if met else "未達"])
    md = [f"# 目標値との比較(現在 `{cur['head']}`)\n", table(["指標", "基準", "現在", "目標(以下)", "判定"], rows)]
    return "\n".join(md), unmet


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", type=Path, help="出力ディレクトリ(--check-baseline / --update-baseline 時は省略可)")
    parser.add_argument("--jobs", type=int, default=cap_jobs(4), help="clang-tidy / clang-query の並列数")
    parser.add_argument("--top", type=int, default=40, help="上位の表に載せる件数")
    parser.add_argument("--compare", type=Path, help="基準の metrics.json。差を compare.md に書く")
    parser.add_argument("--targets", type=Path, help="目標値の JSON(指標名: 上限)。判定を targets.md に書く")
    parser.add_argument(
        "--check-baseline",
        choices=("fast", "full"),
        help="lint-baseline.json の search_metrics と比べ、増えていれば失敗する(fast は clang 不要の5指標、full は全23指標)",
    )
    parser.add_argument(
        "--update-baseline",
        action="store_true",
        help="全23指標を実測して lint-baseline.json の search_metrics を更新する",
    )
    parser.add_argument(
        "--warn-only", action="store_true", help="--check-baseline の超過を表示するだけで成功にする (pre-commit 用)"
    )
    args = parser.parse_args(argv)

    if not args.out and not args.check_baseline and not args.update_baseline:
        parser.error("--out、--check-baseline、--update-baseline のいずれかを指定してください")

    files, include_info = measure_files()

    if args.check_baseline == "fast" and not args.out and not args.update_baseline:
        measured = summarize_files_only(files, include_info)
        try:
            baseline = load_metrics_baseline()
        except (OSError, ValueError) as exc:
            print(f"{exc}", file=sys.stderr)
            return 1
        errors, notices = compare_baseline(measured, baseline, FAST_BASELINE_KEYS)
        for line in errors:
            print(f"search の指標が増えています: {line}", file=sys.stderr)
        if errors:
            print(
                f"増やす理由がある場合は、同じ commit で `{BASELINE_PATH.name}` を書き換えてください"
                " (`measure_search_metrics.py --update-baseline`)",
                file=sys.stderr,
            )
        for line in notices:
            print(f"search の指標が減っています。`--update-baseline` で基準値を下げてください: {line}")
        return 1 if errors and not args.warn_only else 0

    tmp_parent = args.out if args.out else None
    if args.out:
        args.out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="kh-metrics-", dir=tmp_parent) as tmp:
        functions, records, errors_count = measure_clang(args.jobs, Path(tmp))
    if errors_count:
        print(
            f"clang-tidy が error を {errors_count} 件出しました。フラグと submodule を確かめてください",
            file=sys.stderr,
        )
        return 1

    summary = summarize(files, functions, records, include_info)

    if args.out:
        head = subprocess.run(
            ["git", "rev-parse", "--short=9", "HEAD"], cwd=ROOT, capture_output=True, text=True, check=True
        ).stdout
        data = {
            "head": head.strip(),
            "summary": summary,
            "files": files,
            "functions": functions,
            "records": records,
            "includes": include_info,
        }
        (args.out / "metrics.json").write_text(json.dumps(data, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
        (args.out / "metrics.md").write_text(render(data, args.top), encoding="utf-8")
        if args.compare:
            base = json.loads(args.compare.read_text(encoding="utf-8"))
            (args.out / "compare.md").write_text(render_compare(base, data), encoding="utf-8")
        print(json.dumps(summary, ensure_ascii=False, indent=1))
        if args.targets:
            base = json.loads(args.compare.read_text(encoding="utf-8")) if args.compare else None
            text, unmet = render_targets(json.loads(args.targets.read_text(encoding="utf-8")), base, data)
            (args.out / "targets.md").write_text(text, encoding="utf-8")
            print(f"目標に届いていない指標: {unmet}")

    if args.update_baseline:
        write_metrics_baseline(summary)
        print(f"{BASELINE_PATH.name} の {BASELINE_SECTION} を更新しました")
        return 0

    if args.check_baseline:
        try:
            baseline = load_metrics_baseline()
        except (OSError, ValueError) as exc:
            print(f"{exc}", file=sys.stderr)
            return 1
        keys = FAST_BASELINE_KEYS if args.check_baseline == "fast" else FULL_BASELINE_KEYS
        errors, notices = compare_baseline(summary, baseline, keys)
        for line in errors:
            print(f"search の指標が増えています: {line}", file=sys.stderr)
        if errors:
            print(
                f"増やす理由がある場合は、同じ commit で `{BASELINE_PATH.name}` を書き換えてください"
                " (`measure_search_metrics.py --update-baseline`)",
                file=sys.stderr,
            )
        for line in notices:
            print(f"search の指標が減っています。`--update-baseline` で基準値を下げてください: {line}")
        return 1 if errors and not args.warn_only else 0

    return 0


if __name__ == "__main__":
    sys.exit(main())
