#!/usr/bin/env python3
"""変更された user-engine の C++ ファイルを clangd-tidy で検査する。"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "source/engine/user-engine/script"))
from job_limit import cap_jobs

ROOT = Path(__file__).resolve().parents[1]

SOURCE_ROOT = ROOT / "source"
USER_ENGINE_ROOT = SOURCE_ROOT / "engine" / "user-engine"
SOURCE_DIR = USER_ENGINE_ROOT / "srcs"
TEST_DIR = USER_ENGINE_ROOT / "tests"
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".cu"}
HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".hxx"}
CXX_SUFFIXES = SOURCE_SUFFIXES | HEADER_SUFFIXES


def git_paths(*args: str) -> list[Path]:
    result = subprocess.run(["git", *args], cwd=ROOT, check=True, capture_output=True)
    return [ROOT / path for path in result.stdout.decode().split("\0") if path]


def changed_paths() -> list[Path]:
    staged = git_paths("diff", "--cached", "--name-only", "--diff-filter=ACMR", "-z")
    if staged:
        return staged
    return git_paths("diff", "HEAD", "--name-only", "--diff-filter=ACMR", "-z") + git_paths(
        "ls-files", "--others", "--exclude-standard", "-z"
    )


def target_paths(arguments: list[str]) -> list[Path]:
    paths = [ROOT / path for path in arguments] if arguments else changed_paths()
    result = []
    for path in paths:
        path = path.resolve()
        if path.is_file() and path.suffix.lower() in CXX_SUFFIXES and path.is_relative_to(USER_ENGINE_ROOT):
            result.append(path)
    return sorted(set(result))


def database_files(database: Path) -> set[Path]:
    try:
        entries = json.loads(database.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return set()
    files = set()
    for entry in entries if isinstance(entries, list) else []:
        if not isinstance(entry, dict) or not isinstance(entry.get("file"), str):
            continue
        directory = Path(entry.get("directory", database.parent))
        file_path = Path(entry["file"])
        files.add((directory / file_path).resolve() if not file_path.is_absolute() else file_path.resolve())
    return files


def find_database(paths: list[Path]) -> Path | None:
    for directory in (ROOT, SOURCE_ROOT):
        database = directory / "compile_commands.json"
        if database.is_file() and all(path in database_files(database) for path in paths):
            return directory
    return None


def source_for_header(header: Path) -> Path | None:
    for suffix in SOURCE_SUFFIXES:
        source = header.with_suffix(suffix)
        if source.is_file():
            return source
    return None


def source_paths(paths: list[Path]) -> list[Path]:
    sources = [path for path in paths if path.suffix.lower() in SOURCE_SUFFIXES]
    sources += [
        source
        for path in paths
        if path.suffix.lower() in HEADER_SUFFIXES
        for source in [source_for_header(path)]
        if source
    ]
    return sorted(set(sources))


def is_checkable(path: Path) -> bool:
    return path.is_relative_to(SOURCE_DIR) or path.is_relative_to(TEST_DIR)


def seed_sources(paths: list[Path]) -> list[Path]:
    """対になる .cpp が無いヘッダ用に、同じ領域の .cpp を database の種として選ぶ。"""
    seeds = []
    for root in (SOURCE_DIR, TEST_DIR):
        if any(
            path.is_relative_to(root) and path.suffix.lower() in HEADER_SUFFIXES and source_for_header(path) is None
            for path in paths
        ):
            seeds.append(next(iter(sorted(root.rglob("*.cpp"))), None))
    return [seed for seed in seeds if seed is not None]


def make_requests(paths: list[Path]) -> list[tuple[Path, list[str]]]:
    sources = sorted(set(source_paths(paths)) | set(seed_sources(paths)))
    production = [path for path in sources if path.is_relative_to(SOURCE_DIR)]
    tests = [path for path in sources if path.is_relative_to(TEST_DIR)]
    if len(production) + len(tests) != len(sources):
        raise RuntimeError("srcs または tests 配下に対応する C++ ファイルだけを指定してください")

    requests = []
    if production:
        targets = [str(Path("..") / "obj" / path.relative_to(SOURCE_ROOT).with_suffix(".o")) for path in production]
        requests.append((SOURCE_ROOT, sorted(set(targets))))
    if tests:
        object_root = Path("../../../test_obj/source/engine/user-engine/tests")
        targets = [str(object_root / path.relative_to(USER_ENGINE_ROOT).with_suffix(".o")) for path in tests]
        requests.append((USER_ENGINE_ROOT, sorted(set(targets))))
    return requests


def generate_database(paths: list[Path]) -> tempfile.TemporaryDirectory:
    bear = shutil.which("bear")
    if bear is None:
        raise RuntimeError("compilation database がないため bear が必要です (例: sudo apt install bear)")
    requests = make_requests(paths)
    if not requests:
        raise RuntimeError("compilation database の生成対象がありません")

    temporary = tempfile.TemporaryDirectory(prefix="clangd-tidy-")
    database = Path(temporary.name) / "compile_commands.json"
    for index, (directory, targets) in enumerate(requests):
        command = [bear]
        if index:
            command.append("--append")
        command += [
            "--output",
            str(database),
            "--",
            "make",
            "-B",
            f"-j{cap_jobs(os.cpu_count() or 1)}",
            "-C",
            str(directory),
            "COMPILER=clang++",
        ]
        if directory == SOURCE_ROOT:
            command.append("TARGET_CPU=AVX2")
        command += targets
        result = subprocess.run(command, cwd=ROOT, check=False)
        if result.returncode != 0:
            temporary.cleanup()
            raise RuntimeError(f"compilation database の生成に失敗しました: {result.returncode}")
    if not all(path in database_files(database) for path in source_paths(paths)):
        temporary.cleanup()
        raise RuntimeError("compilation database が空か、対象ファイルを含みません")
    return temporary


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="*", help="省略時は staged 差分、または HEAD との差分を使う")
    parser.add_argument(
        "--fail-on-severity",
        choices=("error", "warn", "info", "hint"),
        default="warn",
        help="この severity 以上の診断で失敗する",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    paths = target_paths(args.files)
    for path in paths:
        if not is_checkable(path):
            print(
                f"{path.relative_to(ROOT)}: srcs・tests 外のため検査をスキップします",
                file=sys.stderr,
            )
    paths = [path for path in paths if is_checkable(path)]
    if not paths:
        print("検査対象の user-engine C++ ファイルはありません")
        return 0

    clangd = shutil.which("clangd")
    clangd_tidy = shutil.which("clangd-tidy")
    if clangd is None or clangd_tidy is None:
        hints = {
            "clangd": "sudo apt install clangd",
            "clangd-tidy": "pipx install clangd-tidy",
        }
        for name, path in (("clangd", clangd), ("clangd-tidy", clangd_tidy)):
            if path is None:
                print(
                    f"必要なコマンドが見つかりません: {name} (例: {hints[name]})",
                    file=sys.stderr,
                )
        return 1

    generated = None
    try:
        database_directory = find_database(paths)
        if database_directory is None:
            generated = generate_database(paths)
            database_directory = Path(generated.name)
        command = [
            clangd_tidy,
            "--fail-on-severity",
            args.fail_on_severity,
            "--clangd-executable",
            clangd,
            "--compile-commands-dir",
            str(database_directory),
            *(str(path.relative_to(ROOT)) for path in paths),
        ]
        return subprocess.run(command, cwd=ROOT, check=False).returncode
    except (OSError, subprocess.CalledProcessError, RuntimeError, ValueError) as error:
        print(error, file=sys.stderr)
        return 1
    finally:
        if generated is not None:
            generated.cleanup()


if __name__ == "__main__":
    raise SystemExit(main())
