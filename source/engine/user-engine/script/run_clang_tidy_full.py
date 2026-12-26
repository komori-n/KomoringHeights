#!/usr/bin/env python3
"""clang-tidy 本体を全翻訳単位へ実行する手動ターゲット (make lint-full) の本体。

commit 時の clangd-tidy は bugprone-use-after-move と bugprone-unchecked-optional-access を実行しない。
このツールは一時 compile database を作り、run-clang-tidy で同じ設定を本体実行して補う。
全体で約4分かかる (32 コア)。PV 変更時や統合前に手動で回す。

bugprone-unchecked-optional-access は PV 側に既知の件があるため、件数を基準値ファイル `lint-baseline.json` の
`optional_access` と比べ、超えたときだけ失敗にする。減ったときは通し、基準値を下げるよう案内する。
--fail-on-optional を付けると、既知の件も含めて全件を失敗に数える。

`--changed [BASE]` は、BASE(既定 HEAD)から変更した `srcs`・`tests` のファイルだけを検査する (make lint-changed)。
未追跡のファイルも含める。変更した `.cpp` はそのまま、変更した `.hpp` はそれを(推移的に) include する `.cpp` を
翻訳単位として実行し、報告は変更したファイルの診断だけに絞る。commit 時の hook で初めて見つかる
複雑度などの上限超過を、commit 前に数秒から数十秒で確かめるためのもの。
optional-access の件数は全体の基準値と比べられないため、変更ファイルの件数を表示するだけにする。
"""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import check_lint_baseline
from job_limit import cap_jobs

USER_ENGINE = Path(__file__).resolve().parent.parent
REPO_ROOT = USER_ENGINE.parents[2]
OPTIONAL_CHECK = "bugprone-unchecked-optional-access"
WARNING_RE = re.compile(r"^(?P<loc>\S+:\d+:\d+): warning: .* \[(?P<check>[^\]]+)\]$")
INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.MULTILINE)
SOURCE_SUFFIXES = (".cpp", ".hpp")


def source_files() -> list[Path]:
    """検査対象になりうる `srcs`・`tests` の `.cpp`・`.hpp`。"""
    files: list[Path] = []
    for root in ("srcs", "tests"):
        for suffix in SOURCE_SUFFIXES:
            files += sorted((USER_ENGINE / root).glob(f"**/*{suffix}"))
    return files


def build_compile_commands(files: list[Path]) -> list[dict]:
    ue = str(USER_ENGINE)
    flags = [
        "clang++", "-std=c++17", "-fno-exceptions", "-O2", "-fpermissive",
        "-DUNICODE", "-DNO_EXCEPTIONS", '-DTARGET_CPU="AVX2"', "-DUSER_ENGINE",
        "-Wall", "-Wextra", "-DKOMORI_VISIT_HISTORY_VERIFY_SNAPSHOT", "-mavx2", "-mbmi2",
        "-isystem", f"{REPO_ROOT}/third-party/googletest/googletest/include",
        "-isystem", f"{REPO_ROOT}/third-party/googletest/googlemock/include",
        f"-I{REPO_ROOT}/third-party/saturation_arithmetic",
        f"-I{ue}/srcs", "-isystem", f"{ue}/../..", f"-I{ue}/tests", f"-I{ue}",
    ]  # fmt: skip
    return [{"directory": ue, "file": str(f), "arguments": flags + ["-c", str(f)]} for f in files if f.suffix == ".cpp"]


def direct_includes(path: Path, known: set[Path]) -> set[Path]:
    """`path` が `#include "..."` で直接読む `srcs`・`tests` のファイル。"""
    found: set[Path] = set()
    for name in INCLUDE_RE.findall(path.read_text(errors="replace")):
        for base in (path.parent, USER_ENGINE / "srcs", USER_ENGINE / "tests"):
            candidate = Path(os.path.normpath(base / name))
            if candidate in known:
                found.add(candidate)
                break
    return found


def affected_translation_units(changed: set[Path], includes: dict[Path, set[Path]]) -> set[Path]:
    """変更ファイルの `.cpp` と、変更した `.hpp` を推移的に include する `.cpp`。"""
    included_by: dict[Path, set[Path]] = {}
    for file, targets in includes.items():
        for target in targets:
            included_by.setdefault(target, set()).add(file)
    reached = set(changed)
    pending = list(changed)
    while pending:
        for parent in included_by.get(pending.pop(), ()):
            if parent not in reached:
                reached.add(parent)
                pending.append(parent)
    return {f for f in reached if f.suffix == ".cpp"}


def changed_source_files(base: str, known: set[Path]) -> set[Path]:
    """BASE から変更した(未追跡を含む)`srcs`・`tests` の `.cpp`・`.hpp`。削除したファイルは除く。"""
    names: list[str] = []
    for cmd in (
        ["git", "diff", "--name-only", "--diff-filter=ACMR", base, "--"],
        ["git", "ls-files", "--others", "--exclude-standard"],
    ):
        proc = subprocess.run(cmd, cwd=REPO_ROOT, capture_output=True, text=True, check=True)
        names += proc.stdout.splitlines()
    return {path for path in (REPO_ROOT / name for name in names) if path in known}


def file_pattern(files: list[Path]) -> str:
    return r"^(" + "|".join(re.escape(str(f)) for f in sorted(files)) + r")$"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-j", "--jobs", type=int, default=0, help="並列数 (0 なら run-clang-tidy の既定)")
    parser.add_argument("--fail-on-optional", action="store_true", help=f"{OPTIONAL_CHECK} も失敗に数える")
    parser.add_argument(
        "--changed",
        nargs="?",
        const="HEAD",
        metavar="BASE",
        help="BASE(既定 HEAD)から変更した srcs・tests のファイルだけを検査する",
    )
    args = parser.parse_args()

    all_files = source_files()
    changed: set[Path] | None = None
    units = [f for f in all_files if f.suffix == ".cpp"]
    if args.changed is not None:
        known = set(all_files)
        changed = changed_source_files(args.changed, known)
        units = sorted(affected_translation_units(changed, {f: direct_includes(f, known) for f in all_files}))
        if not units:
            print("lint-changed: srcs・tests に変更したファイルがありません")
            return 0
        print(f"lint-changed: 変更 {len(changed)} ファイル、翻訳単位 {len(units)} 件")

    with tempfile.TemporaryDirectory(prefix="kh-lint-full-") as db:
        Path(db, "compile_commands.json").write_text(json.dumps(build_compile_commands(units)))
        cmd = ["run-clang-tidy", "-quiet", "-p", db, "-header-filter=(^|/)(srcs|tests)/.*\\.hpp$"]
        # run-clang-tidy の既定は CPU 数。MAX_JOBS がなければ -j を渡さないのと同じになる。
        cmd += ["-j", str(args.jobs if args.jobs > 0 else cap_jobs(os.cpu_count() or 1))]
        cmd.append(
            file_pattern(units)
            if changed is not None
            else r"^" + re.escape(str(USER_ENGINE)) + r"/(srcs|tests)/.*\.cpp$"
        )
        proc = subprocess.run(cmd, cwd=USER_ENGINE, capture_output=True, text=True, check=False)

    seen: dict[tuple[str, str], None] = {}
    for line in proc.stdout.splitlines():
        m = WARNING_RE.match(line)
        if m and (changed is None or Path(m["loc"].rsplit(":", 2)[0]) in changed):
            seen[(m["loc"], m["check"])] = None
    optional = [loc for loc, check in seen if check == OPTIONAL_CHECK]
    others = [(loc, check) for loc, check in seen if check != OPTIONAL_CHECK]
    for loc, check in others:
        print(f"{loc}: {check}")
    if args.fail_on_optional:
        for loc in optional:
            print(f"{loc}: {OPTIONAL_CHECK}")
    if changed is not None:
        print(
            f"lint-changed: {len(others)} diagnostics, {len(optional)} {OPTIONAL_CHECK} (変更ファイルのみ。基準値とは比べない)"
        )
        if proc.returncode != 0 and not seen:
            sys.stderr.write(proc.stderr[-2000:])
            return proc.returncode
        return 1 if others or (args.fail_on_optional and optional) else 0
    known = check_lint_baseline.load_baseline()[check_lint_baseline.OPTIONAL_KEY]
    print(f"lint-full: {len(others)} diagnostics, {len(optional)} {OPTIONAL_CHECK} (baseline {known}, PV side)")
    if proc.returncode != 0 and not seen:
        sys.stderr.write(proc.stderr[-2000:])
        return proc.returncode
    return 1 if others or (args.fail_on_optional and optional) or optional_exceeds_baseline(len(optional), known) else 0


def optional_exceeds_baseline(count: int, baseline: int) -> bool:
    """optional-access の件数が基準値を超えたら True。減ったときは基準値を下げるよう案内する。"""
    if count > baseline:
        print(
            f"{OPTIONAL_CHECK} が基準値 {baseline} 件を超えて {count} 件になりました。"
            f"直すか、同じ commit で `{check_lint_baseline.BASELINE_PATH.name}` の optional_access を書き換えてください"
            "(基準値を上げる理由は commit message に書いてください)",
            file=sys.stderr,
        )
    elif count < baseline:
        print(f"{OPTIONAL_CHECK} が基準値 {baseline} 件より減って {count} 件です。基準値を {count} に下げてください")
    return count > baseline


if __name__ == "__main__":
    sys.exit(main())
