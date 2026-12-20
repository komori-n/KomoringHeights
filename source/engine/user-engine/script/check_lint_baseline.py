#!/usr/bin/env python3
"""抑制コメントと既知件数の種類別の数を、基準値ファイル `lint-baseline.json` と比べる。

検査を通すために抑制を足す抜け道をふさぐ。現在の件数が基準値より多ければ失敗する。増やす正当な理由が
ある場合は、同じ commit で `lint-baseline.json` を書き換える。基準値を上げる理由は commit message に書く。
現在の件数が基準値より少なければ通すが、基準値を下げるよう案内する (下げないと、減らした分だけ別の抑制を
足せてしまう)。

`optional_access` (bugprone-unchecked-optional-access の既知件数) は clang-tidy 本体の実行が要り、この hook
では測れない。`make lint-full` の `run_clang_tidy_full.py` が同じ基準値と比べる。

使い方:
  python3 script/check_lint_baseline.py            # 比較 (超過は失敗)
  python3 script/check_lint_baseline.py --warn-only # 超過を表示するだけ
  python3 script/check_lint_baseline.py --staged --warn-only
      # pre-commit から呼ぶ。staged 差分が基準値を上げずに抑制を増やしたときだけ失敗し、全体の超過は表示だけにする
  python3 script/check_lint_baseline.py --update   # 実測値で基準値ファイルを書き換える (optional_access は保つ)
"""

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

from check_file_lines import IGNORE_RE

USER_ENGINE_DIR = Path(__file__).resolve().parent.parent
BASELINE_PATH = USER_ENGINE_DIR / "lint-baseline.json"
OPTIONAL_KEY = "optional_access"

# 種類 -> (対象ファイルの拡張子, 行頭から見た抑制コメントの正規表現, 対象ディレクトリ)。
# 説明文書やこのツール自身の文字列は数えないよう、コメント記法まで含めて照合する。
_C_SUFFIXES = (".cpp", ".hpp", ".h")
# NOLINTEND は NOLINTBEGIN と対なので数えない。
_NOLINT_RE = re.compile(r"NOLINT(?!END)")
_FILE_LINES_RE = IGNORE_RE
_MARKDOWNLINT_RE = re.compile(r"^\s*<!--\s*markdownlint-disable\b")
_SHELLCHECK_RE = re.compile(r"^\s*#\s*shellcheck disable=")
_NOQA_RE = re.compile(r"#\s*noqa\b")
_TSAN_RE = re.compile(r"^TSAN_EXCLUDED_GTESTS\s*:?=\s*(?P<value>\S*)")

LINE_RULES: dict[str, tuple[tuple[str, ...], re.Pattern[str], str]] = {
    "nolint": (_C_SUFFIXES, _NOLINT_RE, ""),
    "check_file_lines_ignore": (_C_SUFFIXES, _FILE_LINES_RE, "srcs/"),
    "markdownlint_disable": ((".md",), _MARKDOWNLINT_RE, ""),
    "shellcheck_disable": ((".sh",), _SHELLCHECK_RE, ""),
    "noqa": ((".py",), _NOQA_RE, ""),
}
MEASURED_KEYS = [*LINE_RULES, "tsan_excluded_gtests"]
ALL_KEYS = [*MEASURED_KEYS, OPTIONAL_KEY]


def list_tracked_files(root: Path) -> list[str]:
    """`root` 以下の git 管理ファイルを `root` からの相対パスで返す (衝突時の重複 stage を除く)。"""
    # linked worktree の hook は GIT_DIR を渡す。残すと git が cwd を作業ツリーの根とみなし、パスが root 基準でなくなる。
    env = {k: v for k, v in os.environ.items() if k not in ("GIT_DIR", "GIT_WORK_TREE")}
    out = subprocess.run(
        ["git", "ls-files", "-z", "--", "."], cwd=root, env=env, capture_output=True, check=True
    ).stdout.decode("utf-8")
    return list(dict.fromkeys(p for p in out.split("\0") if p))


def count_text(rel: str, text: str) -> dict[str, int]:
    """相対パス `rel` のファイルの内容 `text` に含まれる、種類別の抑制件数を返す。"""
    counts = dict.fromkeys(MEASURED_KEYS, 0)
    suffix = Path(rel).suffix
    rules = [(k, rx) for k, (sfx, rx, prefix) in LINE_RULES.items() if suffix in sfx and rel.startswith(prefix)]
    is_makefile = Path(rel).name == "Makefile"
    if not rules and not is_makefile:
        return counts
    for line in text.splitlines():
        for key, rx in rules:
            if rx.search(line):
                counts[key] += 1
        if is_makefile:
            m = _TSAN_RE.match(line)
            if m:
                counts["tsan_excluded_gtests"] += len([t for t in m["value"].split(":") if t])
    return counts


def measure(root: Path, relative_paths: list[str]) -> dict[str, int]:
    """`root` 基準の `relative_paths` を走査し、種類別の抑制件数を返す。"""
    counts = dict.fromkeys(MEASURED_KEYS, 0)
    for rel in relative_paths:
        path = root / rel
        if not path.is_file():
            continue
        for key, n in count_text(rel, path.read_text(encoding="utf-8", errors="replace")).items():
            counts[key] += n
    return counts


def _git(root: Path, *args: str) -> subprocess.CompletedProcess:
    # linked worktree の hook は GIT_DIR を渡す。残すと root 基準のパスにならない。
    env = {k: v for k, v in os.environ.items() if k not in ("GIT_DIR", "GIT_WORK_TREE")}
    return subprocess.run(["git", *args], cwd=root, env=env, capture_output=True, check=False)


def _git_show(root: Path, spec: str) -> str | None:
    r = _git(root, "show", spec)
    return r.stdout.decode("utf-8", errors="replace") if r.returncode == 0 else None


def staged_increases(root: Path) -> list[str]:
    """staged 差分が抑制を増やし、かつ同じ commit で基準値を上げていない種類の説明を返す。"""
    out = _git(root, "diff", "--cached", "--relative", "--name-only", "--diff-filter=ACMRD", "-z", "--", ".")
    delta = dict.fromkeys(MEASURED_KEYS, 0)
    for rel in (p for p in out.stdout.decode("utf-8").split("\0") if p):
        new_counts = count_text(rel, _git_show(root, f":./{rel}") or "")
        old_counts = count_text(rel, _git_show(root, f"HEAD:./{rel}") or "")
        for key in MEASURED_KEYS:
            delta[key] += new_counts[key] - old_counts[key]
    grown = [k for k in MEASURED_KEYS if delta[k] > 0]
    if not grown:
        return []
    name = BASELINE_PATH.name
    try:
        new_base = json.loads(_git_show(root, f":./{name}") or "")["counts"]
        old_base = json.loads(_git_show(root, f"HEAD:./{name}") or "")["counts"]
    except (ValueError, KeyError, TypeError):
        new_base, old_base = {}, {}
    return [
        f"{k}: +{delta[k]} 件 (基準値 {old_base.get(k)} -> {new_base.get(k)})"
        for k in grown
        if not (isinstance(new_base.get(k), int) and isinstance(old_base.get(k), int) and new_base[k] > old_base[k])
    ]


def load_baseline(path: Path | None = None) -> dict[str, int]:
    """基準値ファイルを読む。種類の過不足や整数でない値があれば ValueError にする。"""
    path = path or BASELINE_PATH
    data = json.loads(path.read_text(encoding="utf-8"))
    counts = data.get("counts") if isinstance(data, dict) else None
    if not isinstance(counts, dict):
        raise ValueError(f"{path.name}: 'counts' のオブジェクトがありません")
    unknown = sorted(set(counts) - set(ALL_KEYS))
    missing = [k for k in ALL_KEYS if k not in counts]
    if unknown or missing:
        raise ValueError(f"{path.name}: 種類が合いません (不明: {unknown}, 不足: {missing})")
    bad = [k for k, v in counts.items() if isinstance(v, bool) or not isinstance(v, int) or v < 0]
    if bad:
        raise ValueError(f"{path.name}: 0 以上の整数でない値があります: {bad}")
    return dict(counts)


def compare(measured: dict[str, int], baseline: dict[str, int]) -> tuple[list[str], list[str]]:
    """(増加の違反, 減少の案内) を返す。"""
    errors, notices = [], []
    for key in MEASURED_KEYS:
        if measured[key] > baseline[key]:
            errors.append(f"{key}: {measured[key]} 件 (基準値 {baseline[key]} 件)")
        elif measured[key] < baseline[key]:
            notices.append(f"{key}: {measured[key]} 件 (基準値 {baseline[key]} 件)")
    return errors, notices


def write_baseline(counts: dict[str, int], path: Path | None = None) -> None:
    path = path or BASELINE_PATH
    body = json.loads(path.read_text(encoding="utf-8")) if path.exists() else {}
    if not isinstance(body, dict):
        body = {}
    body["counts"] = {k: counts[k] for k in ALL_KEYS}
    path.write_text(json.dumps(body, indent=2) + "\n", encoding="utf-8")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--update", action="store_true", help="実測値で基準値ファイルを書き換える")
    parser.add_argument("--warn-only", action="store_true", help="超過を表示するだけで成功にする (pre-commit 用)")
    parser.add_argument(
        "--staged", action="store_true", help="staged 差分が基準値を上げずに抑制を増やしていれば失敗にする"
    )
    args = parser.parse_args(argv[1:])
    grown = staged_increases(USER_ENGINE_DIR) if args.staged else []
    for line in grown:
        print(f"この commit が抑制を増やしています: {line}", file=sys.stderr)
    if grown:
        print(
            f"増やす理由がある場合は、同じ commit で `{BASELINE_PATH.name}` を書き換えてください"
            " (`--update`)。基準値を上げる理由は commit message に書いてください",
            file=sys.stderr,
        )

    measured = measure(USER_ENGINE_DIR, list_tracked_files(USER_ENGINE_DIR))
    if args.update:
        old = load_baseline() if BASELINE_PATH.exists() else {OPTIONAL_KEY: 0}
        write_baseline({**measured, OPTIONAL_KEY: old[OPTIONAL_KEY]})
        print(f"{BASELINE_PATH.name} を更新しました。増やした場合は理由を commit message に書いてください")
        return 0
    try:
        baseline = load_baseline()
    except (OSError, ValueError) as e:
        print(f"{e}", file=sys.stderr)
        return 1
    errors, notices = compare(measured, baseline)
    for line in errors:
        print(f"抑制が増えています: {line}", file=sys.stderr)
    if errors:
        print(
            f"増やす理由がある場合は、同じ commit で `{BASELINE_PATH.name}` を書き換えてください"
            " (`--update`)。基準値を上げる理由は commit message に書いてください",
            file=sys.stderr,
        )
    for line in notices:
        print(f"抑制が減っています。`--update` で基準値を下げてください: {line}")
    if grown:
        return 1
    return 1 if errors and not args.warn_only else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
