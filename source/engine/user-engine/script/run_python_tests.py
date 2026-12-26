#!/usr/bin/env python3
"""Pythonテストを並列に実行し、skipされたテストの件数と理由を要約する。

軽いファイルは1プロセスにまとめて実行する（unittestのloaderで全ファイルを1回で読む）。
PER_TEST_FILES に挙げた重いファイルは、テスト1件ごとに別プロセスへ分けて並列に実行する。
skipは失敗ではないが、前提（ビルド済みバイナリ、調査用のデータ、環境変数）が無いと黙って
テストが抜けるので、末尾に理由ごとの件数を必ず出す。
"""

import argparse
import json
import os
import re
import subprocess
import sys
import time
import unittest
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import normal_engine
from job_limit import cap_jobs

RESULT_PREFIX = "@@PYTEST_RESULT@@"
USER_ENGINE_DIR = Path(__file__).resolve().parent.parent
# 通常engineを起動する重いファイル。1ファイル内の直列実行が全体の律速になるため、テスト単位で分ける。
PER_TEST_FILES = {"usi_final_pv_test.py"}
# 通常engineを使わないが1ファイルの直列実行が律速になる重いファイルは、ファイル自身にこの行を書く。
# 指定したチャンク数に分けて並列に実行する。名前の一覧を持たないのは、子ディレクトリが無い checkout でも同じ指定で動くようにするため。
SPLIT_MARKER = re.compile(r"^# run_python_tests: split=(\d+)$", re.MULTILINE)
# 一時gitリポジトリとworktreeを大量作成するため並列実行時に律速する重いファイル。
# 既定の fast（make test）から除外し、slow（make test-slow）で実行する。
SLOW_FILES = {"copy_worktree_build_artifacts_test.py"}
# 1ファイル内の一部だけを slow に移すテスト（`Class.method`）。PER_TEST_FILES のファイルだけに使える。
# 既定の fast（make test）は除外し、slow（make test-slow）はこれだけを実行する。
# 守る内容: 長さ・駒余りの回帰（rank982）、暫定score境界の4通り×3局面、
# go nodes の現探索限定、conditional bounds の MultiPV、root 反証と node 停止の USI 結果。
SLOW_TESTS: dict[str, set[str]] = {
    "usi_final_pv_test.py": {
        "FinalPvUsiTest.test_unused_piece_constraints_do_not_block_shorter_pv_rank982_length_first",
        "FinalPvUsiTest.test_unused_piece_constraints_do_not_block_shorter_pv_rank982_no_length_first",
        "FinalPvUsiTest.test_provisional_score_bounds_survive_disabled_or_failed_pv",
        "FinalPvUsiTest.test_go_nodes_overrides_option_only_for_current_search",
    },
}
# 通常engineを使う軽いファイル。テスト単位には分けないが、engineが無いときは preflight で理由を1回だけ出す。
LIGHT_ENGINE_FILES = {
    "check_static_init_test.py",
    "check_usi_options_ja_test.py",
    "check_usi_smoke_test.py",
    "short1000_exact_length_test.py",
}
# 軽いファイルをまとめるプロセス数。1にすると直列実行になり、重いファイルが律速して遅くなる。
LIGHT_BUCKETS = 8


def default_test_files(select: str = "all") -> list[Path]:
    files = [
        *(USER_ENGINE_DIR / "script").glob("*_test.py"),
        *(USER_ENGINE_DIR / "script").glob("*/*_test.py"),
        *(USER_ENGINE_DIR / "tests/python").glob("test_*.py"),
    ]
    if select == "fast":
        files = [f for f in files if f.name not in SLOW_FILES]
    elif select == "slow":
        files = [f for f in files if f.name in SLOW_FILES or f.name in SLOW_TESTS]
    return sorted(files)


def split_count(path: Path) -> int:
    m = SPLIT_MARKER.search(path.read_text())
    return int(m.group(1)) if m else 0


def split_into_buckets(files: list[Path], count: int) -> list[list[Path]]:
    """ファイルサイズが偏らないよう、大きい順に最も軽いバケットへ詰める。"""
    buckets: list[list[Path]] = [[] for _ in range(count)]
    loads = [0] * count
    for f in sorted(files, key=lambda f: -f.stat().st_size):
        i = loads.index(min(loads))
        buckets[i].append(f)
        loads[i] += f.stat().st_size
    return buckets


def split_test_ids(test_ids: list[str], chunks: int) -> list[list[str]]:
    """テストID一覧をラウンドロビンで複数チャンクへ分ける（重いクラスが1チャンクへ偏らないようにする）。"""
    count = max(chunks, 1)
    return [chunk for i in range(count) if (chunk := test_ids[i::count])]


def flatten(suite: unittest.TestSuite) -> list[unittest.TestCase]:
    tests: list[unittest.TestCase] = []
    for item in suite:
        tests.extend(flatten(item) if isinstance(item, unittest.TestSuite) else [item])
    return tests


def list_test_ids(path: Path) -> list[str]:
    """ファイル内のテストIDを列挙する（モジュール名を除いた `Class.method`）。"""
    sys.path.insert(0, str(path.parent))
    suite = unittest.defaultTestLoader.loadTestsFromName(path.stem)
    return [test.id().removeprefix(path.stem + ".") for test in flatten(suite)]


def module_file_name(module_to_path: dict[str, Path], test_id: str) -> str | None:
    """テストID（`module.Class.method`）から所属ファイル名を引く。importに失敗したテストは `_FailedTest.module`。"""
    for part in test_id.split("."):
        if part in module_to_path:
            return module_to_path[part].name
    return None


def worker(paths: list[Path], test_ids: list[str]) -> int:
    """複数ファイル（test_ids があれば1ファイルのそのテストだけ）を1プロセスで実行し、
    結果を1行のJSONで標準出力の末尾に書く。"""
    module_to_path = {path.stem: path for path in paths}
    for path in paths:
        sys.path.insert(0, str(path.parent))
    if test_ids:
        suite = unittest.defaultTestLoader.loadTestsFromNames([f"{paths[0].stem}.{name}" for name in test_ids])
    else:
        suite = unittest.defaultTestLoader.loadTestsFromNames([path.stem for path in paths])
    test_id_list = [test.id() for test in flatten(suite)]  # 実行後はsuiteから消えるので先に控える
    result = unittest.TextTestRunner(stream=sys.stderr, verbosity=0).run(suite)
    files: dict[str, dict] = {path.name: {"run": 0, "skips": {}, "failed": False} for path in paths}
    for test_id in test_id_list:
        name = module_file_name(module_to_path, test_id)
        if name:
            files[name]["run"] += 1
    for test, reason in result.skipped:
        name = module_file_name(module_to_path, test.id())
        if name:
            files[name]["skips"][reason] = files[name]["skips"].get(reason, 0) + 1
    for test, _ in result.failures + result.errors:
        name = module_file_name(module_to_path, test.id())
        for entry in files.values() if name is None else [files[name]]:
            entry["failed"] = True
    print(RESULT_PREFIX + json.dumps({"ok": result.wasSuccessful(), "files": files}))
    return 0 if result.wasSuccessful() else 1


def run_one(task: tuple[list[Path], list[str]]) -> list[dict]:
    """1プロセスを実行し、ファイルごとの結果を返す。"""
    paths, test_ids = task
    proc = subprocess.run(
        [sys.executable, str(Path(__file__).resolve()), "--worker", *map(str, paths), "::", *test_ids],
        capture_output=True,
        text=True,
        cwd=USER_ENGINE_DIR,
        check=False,
    )
    summary = {"ok": False, "files": {}}
    for line in proc.stdout.splitlines():
        if line.startswith(RESULT_PREFIX):
            summary = json.loads(line[len(RESULT_PREFIX) :])
    ok = summary["ok"] and proc.returncode == 0
    results = []
    for path in paths:
        entry = summary["files"].get(path.name, {"run": 0, "skips": {}, "failed": True})
        # 1つも結果が取れない（クラッシュ等）ときは全ファイルを失敗として出力を付ける。
        failed = entry["failed"] or not summary["files"] or (not ok and len(paths) == 1)
        results.append(
            {
                "path": path,
                "run": entry["run"],
                "skips": entry["skips"],
                "ok": not failed,
                "output": proc.stderr if failed else "",
            }
        )
    if not ok and not any(not r["ok"] for r in results):
        results[0].update(ok=False, output=proc.stderr)
    return results


def merge_by_file(results: list[dict]) -> list[dict]:
    """テスト単位に分けた結果を、ファイル単位にまとめ直す。"""
    merged: dict[Path, dict] = {}
    for r in results:
        m = merged.setdefault(r["path"], {"run": 0, "ok": True, "skips": Counter(), "path": r["path"], "output": ""})
        m["run"] += r["run"]
        m["ok"] = m["ok"] and r["ok"]
        m["skips"].update(r["skips"])
        if not r["ok"]:
            m["output"] += r["output"]
    return list(merged.values())


def engine_preflight(files: list[Path]) -> bool:
    """通常engineを使うファイルがあるのに engine が使えないときは、1回だけ理由を出して止める。"""
    if not any(f.name in PER_TEST_FILES | LIGHT_ENGINE_FILES for f in files):
        return True
    reason = normal_engine.ensure_built()
    if reason is None or normal_engine.allow_missing():
        return True
    print(
        f"error: {reason}\n(意図して省くときは {normal_engine.ALLOW_ENV}=1。その場合はskipとして要約に出る)",
        file=sys.stderr,
    )
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--worker", action="store_true", help="内部用: files のテストを1プロセスで実行する")
    parser.add_argument(
        "--select",
        choices=("fast", "slow", "all"),
        default="fast",
        help="files 省略時に実行する区分（fast: make test、slow: make test-slow、all: 全件）",
    )
    parser.add_argument("-j", "--jobs", type=int, default=cap_jobs(os.cpu_count() or 1))
    parser.add_argument("files", nargs="*", type=Path, help="省略時は --select に従う（--worker 時はテストID）")
    args = parser.parse_args()
    if args.worker:
        names = [str(f) for f in args.files]
        split = names.index("::") if "::" in names else len(names)
        return worker([Path(n) for n in names[:split]], names[split + 1 :])

    files = [f.resolve() for f in args.files] or default_test_files(args.select)
    if not engine_preflight(files):
        return 1
    start = time.monotonic()
    # 大きいファイルは遅い傾向があるので先に起動し、全体の壁時計時間を縮める。
    ordered = sorted(files, key=lambda f: -f.stat().st_size)
    # 実行時間が長いチャンク・バケットを先に投入し、短い単体テストを空いたワーカーへ流す。
    tasks: list[tuple[list[Path], list[str]]] = []
    splits = {f: split_count(f) for f in ordered}
    for f in ordered:
        if splits[f]:
            tasks.extend(([f], chunk) for chunk in split_test_ids(list_test_ids(f), splits[f]))
    # 軽いファイルは1プロセスにまとめる（interpreter起動とimportの重複を避ける）。
    light = [f for f in ordered if f.name not in PER_TEST_FILES and not splits[f]]
    tasks.extend((bucket, []) for bucket in split_into_buckets(light, LIGHT_BUCKETS) if bucket)
    for f in ordered:
        if f.name in PER_TEST_FILES:
            slow_ids = SLOW_TESTS.get(f.name, set())
            ids = list_test_ids(f)
            if not args.files and args.select == "fast":
                ids = [i for i in ids if i not in slow_ids]
            elif not args.files and args.select == "slow":
                ids = [i for i in ids if i in slow_ids]
            tasks.extend(([f], [test_id]) for test_id in ids)
    with ThreadPoolExecutor(max_workers=max(args.jobs, 1)) as pool:
        results = merge_by_file([r for rs in pool.map(run_one, tasks) for r in rs])

    total_run = sum(r["run"] for r in results)
    skip_by_reason: dict[str, list[tuple[str, int]]] = {}
    for r in results:
        for reason, count in r["skips"].items():
            skip_by_reason.setdefault(reason, []).append((r["path"].name, count))
    failed = [r for r in results if not r["ok"]]
    for r in failed:
        print(f"FAILED: {r['path'].name}\n{r['output']}", file=sys.stderr)

    total_skipped = sum(count for items in skip_by_reason.values() for _, count in items)
    print(
        f"python tests: {len(results)} files, {total_run} tests, {total_skipped} skipped, "
        f"{len(failed)} failed files in {time.monotonic() - start:.1f}s"
    )
    if skip_by_reason:
        print("SKIPPED (前提が無いため実行されなかったテスト):")
        for reason, items in sorted(skip_by_reason.items()):
            where = ", ".join(f"{name} x{count}" for name, count in sorted(items))
            print(f"  - {reason}: {where}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
