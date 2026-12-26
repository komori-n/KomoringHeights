#!/usr/bin/env python3
"""Build and cache KH binaries for a git revision."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import stat
import subprocess
import sys
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

from job_limit import cap_jobs
from tooling_paths import REPO_ROOT, TOOL_SCRIPT_DIR
from usi_process import HelpFormatter

SCHEMA_VERSION = 1
INPUT_REVISION = {
    "argument": "revision",
    "default": "HEAD",
    "resolver": "git rev-parse --verify <revision>^{commit}",
    "description": (
        "Any local git commit-ish accepted by git rev-parse. The revision is "
        "exported with git archive, so uncommitted worktree changes are not included."
    ),
}
BUILD_OPTIONS = {
    "cache_dir": {
        "option": "--cache-dir",
        "default": "local/builds/kh-revisions",
        "description": "Directory for extracted revision sources, binaries, logs, and manifest.json.",
    },
    "target_cpu": {
        "option": "--target-cpu",
        "default": "AVX2",
        "make_variable": "TARGET_CPU",
    },
    "compiler": {
        "option": "--compiler",
        "default": "clang++",
        "make_variable": "COMPILER",
    },
    "jobs": {
        "option": "--jobs",
        "description": "Parallel make jobs; must be positive.",
    },
    "force": {
        "option": "--force",
        "description": "Delete and rebuild an existing cache entry.",
    },
    "dry_run": {
        "option": "--dry-run",
        "description": "Resolve revision and print the build plan without writing files.",
    },
    "build_mate1_helper": {
        "option": "--build-mate1-helper",
        "artifact": "pv_mate1_scan",
        "source": "source/engine/user-engine/script/pv_mate1_scan.cpp",
    },
}


def output_schema() -> dict[str, Any]:
    return {
        "schema": "build_kh_revision_output",
        "version": SCHEMA_VERSION,
        "input_revision": INPUT_REVISION,
        "build_options": BUILD_OPTIONS,
        "stdout": {
            "format": "json",
            "row": {
                "fields": [
                    {"name": "schema", "type": "string"},
                    {"name": "version", "type": "int"},
                    {"name": "revision", "type": "string"},
                    {"name": "commit", "type": "string"},
                    {"name": "short_commit", "type": "string"},
                    {"name": "cache_key", "type": "string"},
                    {"name": "build_dir", "type": "string"},
                    {"name": "worktree", "type": "string"},
                    {"name": "binary", "type": "string"},
                    {"name": "mate1_helper", "type": "string"},
                    {"name": "manifest", "type": "string"},
                    {"name": "build_log", "type": "string"},
                    {"name": "mate1_helper_build_log", "type": "string"},
                    {"name": "build_command", "type": "array<string>"},
                    {"name": "mate1_helper_build_command", "type": "array<string>"},
                    {"name": "mate1_helper_build_env", "type": "object"},
                    {"name": "build_mate1_helper", "type": "bool"},
                    {"name": "cached", "type": "bool"},
                    {"name": "dry_run", "type": "bool"},
                    {"name": "exit_code", "type": "int|null"},
                ]
            },
        },
        "exit_codes": {
            "0": "Binary was cached, already existed, or --dry-run completed.",
            "1": "Revision resolution, archive extraction, or build failed.",
            "2": "Command-line usage error from argparse.",
        },
    }


def run_git(args: list[str]) -> str:
    proc = subprocess.run(
        ["git", *args],
        cwd=REPO_ROOT,
        text=True,
        capture_output=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.strip() or proc.stdout.strip())
    return proc.stdout.strip()


def run_git_in(cwd: Path, args: list[str]) -> str:
    proc = subprocess.run(
        ["git", *args],
        cwd=cwd,
        text=True,
        capture_output=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.strip() or proc.stdout.strip())
    return proc.stdout.strip()


def resolve_commit(revision: str) -> str:
    return run_git(["rev-parse", "--verify", f"{revision}^{{commit}}"])


def safe_token(value: str) -> str:
    return "".join(ch if ch.isalnum() or ch in {".", "-", "_"} else "_" for ch in value)


def build_paths(args: argparse.Namespace, commit: str) -> dict[str, Path | str]:
    short_commit = commit[:12]
    compiler = safe_token(args.compiler)
    cache_key = f"{short_commit}-{safe_token(args.target_cpu)}-{compiler}"
    build_dir = args.cache_dir / cache_key
    return {
        "short_commit": short_commit,
        "cache_key": cache_key,
        "build_dir": build_dir,
        "worktree": build_dir / "worktree",
        "binary": build_dir / "kh-usi-engine",
        "mate1_helper": build_dir / "pv_mate1_scan",
        "manifest": build_dir / "manifest.json",
        "build_log": build_dir / "build.log",
        "mate1_helper_build_log": build_dir / "pv_mate1_scan.build.log",
    }


def make_command(args: argparse.Namespace) -> list[str]:
    return [
        "make",
        f"-j{args.jobs}",
        "normal",
        f"TARGET_CPU={args.target_cpu}",
        f"COMPILER={args.compiler}",
    ]


def mate1_helper_build_command() -> list[str]:
    return [str(TOOL_SCRIPT_DIR / "build_pv_mate1_scan.sh")]


def mate1_helper_build_env(args: argparse.Namespace, paths: dict[str, Path | str]) -> dict[str, str]:
    worktree = paths["worktree"]
    mate1_helper = paths["mate1_helper"]
    assert isinstance(worktree, Path)
    assert isinstance(mate1_helper, Path)
    return {
        "REPO": str(worktree),
        "PROBE_SRC": str(TOOL_SCRIPT_DIR / "pv_mate1_scan.cpp"),
        "OUT": str(mate1_helper),
        "COMPILER": args.compiler,
        "TARGET_CPU": args.target_cpu,
    }


def manifest_data(
    args: argparse.Namespace,
    commit: str,
    paths: dict[str, Path | str],
    *,
    cached: bool,
    dry_run: bool,
    exit_code: int | None,
    submodules: list[dict[str, str]],
) -> dict[str, Any]:
    build_dir = paths["build_dir"]
    worktree = paths["worktree"]
    binary = paths["binary"]
    manifest = paths["manifest"]
    build_log = paths["build_log"]
    mate1_helper = paths["mate1_helper"]
    mate1_helper_build_log = paths["mate1_helper_build_log"]
    assert isinstance(build_dir, Path)
    assert isinstance(worktree, Path)
    assert isinstance(binary, Path)
    assert isinstance(mate1_helper, Path)
    assert isinstance(manifest, Path)
    assert isinstance(build_log, Path)
    assert isinstance(mate1_helper_build_log, Path)
    return {
        "schema": "build_kh_revision_output",
        "version": SCHEMA_VERSION,
        "created_at": datetime.now(UTC).isoformat(),
        "revision": args.revision,
        "commit": commit,
        "short_commit": paths["short_commit"],
        "cache_key": paths["cache_key"],
        "target_cpu": args.target_cpu,
        "compiler": args.compiler,
        "jobs": args.jobs,
        "cache_dir": str(args.cache_dir),
        "build_dir": str(build_dir),
        "worktree": str(worktree),
        "binary": str(binary),
        "mate1_helper": str(mate1_helper),
        "manifest": str(manifest),
        "build_log": str(build_log),
        "mate1_helper_build_log": str(mate1_helper_build_log),
        "build_command": make_command(args),
        "mate1_helper_build_command": mate1_helper_build_command(),
        "mate1_helper_build_env": mate1_helper_build_env(args, paths),
        "build_mate1_helper": args.build_mate1_helper,
        "submodules": submodules,
        "cached": cached,
        "dry_run": dry_run,
        "exit_code": exit_code,
        "notes": args.note,
    }


def print_json(data: dict[str, Any]) -> None:
    print(json.dumps(data, ensure_ascii=False, indent=2))


def remove_existing_build_dir(build_dir: Path) -> None:
    resolved_cache = build_dir.parent.resolve()
    resolved_build = build_dir.resolve()
    if resolved_build == resolved_cache or resolved_cache not in resolved_build.parents:
        raise RuntimeError(f"refusing to remove path outside cache dir: {build_dir}")
    shutil.rmtree(build_dir)


def extract_archive(commit: str, worktree: Path) -> None:
    archive = subprocess.Popen(
        ["git", "archive", "--format=tar", commit],
        cwd=REPO_ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    tar = subprocess.run(
        ["tar", "-xf", "-", "-C", str(worktree)],
        stdin=archive.stdout,
        stderr=subprocess.PIPE,
        check=False,
    )
    if archive.stdout is not None:
        archive.stdout.close()
    _, archive_stderr = archive.communicate()
    if archive.returncode != 0:
        raise RuntimeError(archive_stderr.decode("utf-8", errors="replace").strip())
    if tar.returncode != 0:
        raise RuntimeError(tar.stderr.decode("utf-8", errors="replace").strip())


def init_export_repo(worktree: Path, commit: str) -> None:
    """export 先を単独の git repo にする。

    `make normal` が呼ぶ build_artifact_manifest.py は `git -C <repo>` で HEAD と作業ツリーの
    tree hash を読むため、git 管理外では失敗する。古い commit の Makefile も同じなので、
    Makefile 側ではなく export 先を repo にして対処する。この repo は export 内容だけを持つ
    使い捨てで、元の repo の履歴や index には触れない。
    """
    env = {
        **os.environ,
        "GIT_AUTHOR_NAME": "build_kh_revision",
        "GIT_AUTHOR_EMAIL": "build_kh_revision@localhost",
        "GIT_COMMITTER_NAME": "build_kh_revision",
        "GIT_COMMITTER_EMAIL": "build_kh_revision@localhost",
    }
    for key in (
        "GIT_DIR",
        "GIT_WORK_TREE",
        "GIT_INDEX_FILE",
        "GIT_OBJECT_DIRECTORY",
        "GIT_ALTERNATE_OBJECT_DIRECTORIES",
    ):
        env.pop(key, None)
    for args in (
        ["init", "-q"],
        ["add", "-A", "-f"],
        ["-c", "core.hooksPath=/dev/null", "commit", "-q", "--no-gpg-sign", "-m", f"export of {commit}"],
    ):
        proc = subprocess.run(
            ["git", "-C", str(worktree), *args],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"failed to init export repo: git {' '.join(args)}: {proc.stdout.strip()}")


def gitmodules_text(commit: str) -> str:
    proc = subprocess.run(
        ["git", "show", f"{commit}:.gitmodules"],
        cwd=REPO_ROOT,
        text=True,
        capture_output=True,
        check=False,
    )
    if proc.returncode != 0:
        return ""
    return proc.stdout


def submodule_paths(commit: str) -> list[str]:
    paths = []
    for line in gitmodules_text(commit).splitlines():
        stripped = line.strip()
        if not stripped.startswith("path = "):
            continue
        paths.append(stripped.removeprefix("path = ").strip())
    return paths


def submodule_commit(commit: str, path: str) -> str | None:
    proc = subprocess.run(
        ["git", "ls-tree", commit, path],
        cwd=REPO_ROOT,
        text=True,
        capture_output=True,
        check=False,
    )
    if proc.returncode != 0 or not proc.stdout.strip():
        return None
    fields = proc.stdout.split()
    if len(fields) < 3 or fields[0] != "160000":
        return None
    return fields[2]


def extract_submodule_archive(source: Path, commit: str, destination: Path, git_dir: Path | None = None) -> None:
    destination.mkdir(parents=True, exist_ok=True)
    git_prefix = ["git"] if git_dir is None else ["git", f"--git-dir={git_dir}"]
    archive = subprocess.Popen(
        [*git_prefix, "archive", "--format=tar", commit],
        cwd=source,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    tar = subprocess.run(
        ["tar", "-xf", "-", "-C", str(destination)],
        stdin=archive.stdout,
        stderr=subprocess.PIPE,
        check=False,
    )
    if archive.stdout is not None:
        archive.stdout.close()
    _, archive_stderr = archive.communicate()
    if archive.returncode != 0:
        message = archive_stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"failed to archive submodule {source}: {message}")
    if tar.returncode != 0:
        message = tar.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"failed to extract submodule {source}: {message}")


def is_initialized_submodule(source: Path) -> bool:
    """`source` が自前の git toplevel を持つ(親 repo の一部ではない)か返す。"""
    if not source.is_dir():
        return False
    try:
        top = run_git_in(source, ["rev-parse", "--show-toplevel"])
    except RuntimeError:
        return False
    return Path(top).resolve() == source.resolve()


def has_commit(git_dir: Path, commit: str) -> bool:
    proc = subprocess.run(
        ["git", f"--git-dir={git_dir}", "cat-file", "-e", f"{commit}^{{commit}}"],
        capture_output=True,
        check=False,
    )
    return proc.returncode == 0


def common_dir_module(path: str) -> Path:
    common = Path(run_git(["rev-parse", "--path-format=absolute", "--git-common-dir"]))
    return common / "modules" / path


def extract_submodules(commit: str, worktree: Path) -> list[dict[str, str]]:
    submodules = []
    for path in submodule_paths(commit):
        sub_commit = submodule_commit(commit, path)
        if sub_commit is None:
            continue
        source = REPO_ROOT / path
        if is_initialized_submodule(source):
            run_git_in(source, ["cat-file", "-e", f"{sub_commit}^{{commit}}"])
            extract_submodule_archive(source, sub_commit, worktree / path)
        else:
            module_dir = common_dir_module(path)
            if not has_commit(module_dir, sub_commit):
                raise RuntimeError(
                    f"submodule commit not found: path={path} commit={sub_commit} "
                    f"searched={source} (not initialized), {module_dir}"
                )
            extract_submodule_archive(REPO_ROOT, sub_commit, worktree / path, git_dir=module_dir)
        submodules.append({"path": path, "commit": sub_commit})
    return submodules


def submodule_manifest(commit: str) -> list[dict[str, str]]:
    submodules = []
    for path in submodule_paths(commit):
        sub_commit = submodule_commit(commit, path)
        if sub_commit is not None:
            submodules.append({"path": path, "commit": sub_commit})
    return submodules


def build_engine(args: argparse.Namespace, worktree: Path, build_log: Path) -> int:
    source_dir = worktree / "source"
    with build_log.open("w", encoding="utf-8") as f:
        proc = subprocess.run(
            make_command(args),
            cwd=source_dir,
            text=True,
            stdout=f,
            stderr=subprocess.STDOUT,
            check=False,
        )
    return proc.returncode


def build_mate1_helper(args: argparse.Namespace, paths: dict[str, Path | str]) -> int:
    mate1_helper_build_log = paths["mate1_helper_build_log"]
    assert isinstance(mate1_helper_build_log, Path)
    env = os.environ.copy()
    env.update(mate1_helper_build_env(args, paths))
    with mate1_helper_build_log.open("w", encoding="utf-8") as f:
        proc = subprocess.run(
            mate1_helper_build_command(),
            cwd=REPO_ROOT,
            text=True,
            stdout=f,
            stderr=subprocess.STDOUT,
            check=False,
            env=env,
        )
    return proc.returncode


def copy_binary(worktree: Path, binary: Path) -> None:
    built_binary = worktree / "source" / "kh-usi-engine"
    if not built_binary.exists():
        raise RuntimeError(f"build did not create {built_binary}")
    shutil.copy2(built_binary, binary)
    binary.chmod(binary.stat().st_mode | stat.S_IXUSR)


def is_cached(args: argparse.Namespace, paths: dict[str, Path | str]) -> bool:
    binary = paths["binary"]
    mate1_helper = paths["mate1_helper"]
    manifest = paths["manifest"]
    assert isinstance(binary, Path)
    assert isinstance(mate1_helper, Path)
    assert isinstance(manifest, Path)
    if not binary.exists() or not manifest.exists():
        return False
    return not args.build_mate1_helper or mate1_helper.exists()


def build_missing_mate1_helper(args: argparse.Namespace, paths: dict[str, Path | str]) -> int:
    mate1_helper = paths["mate1_helper"]
    assert isinstance(mate1_helper, Path)

    if args.build_mate1_helper and not mate1_helper.exists():
        exit_code = build_mate1_helper(args, paths)
        if exit_code != 0:
            return exit_code
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Build source/kh-usi-engine from a git revision into a local cache. "
            "The revision is exported with git archive, so the current worktree "
            "is not modified."
        ),
        formatter_class=HelpFormatter,
        epilog="""examples:
  python3 source/engine/user-engine/script/build_kh_revision.py HEAD --dry-run
  python3 source/engine/user-engine/script/build_kh_revision.py HEAD --cache-dir local/builds/kh-revisions --jobs 8
  python3 source/engine/user-engine/script/build_kh_revision.py HEAD --build-mate1-helper --cache-dir local/builds/kh-revisions --jobs 8
  python3 source/engine/user-engine/script/build_kh_revision.py v1.0.0 --target-cpu AVX2 --compiler clang++
  python3 source/engine/user-engine/script/build_kh_revision.py --print-schema
""",
    )
    parser.add_argument("revision", nargs="?", default="HEAD")
    parser.add_argument(
        "--cache-dir",
        type=Path,
        default=Path("local/builds/kh-revisions"),
        help="Directory for extracted sources, binary, build log, and manifest.",
    )
    parser.add_argument("--target-cpu", default="AVX2")
    parser.add_argument("--compiler", default="clang++")
    parser.add_argument("--jobs", type=int, default=cap_jobs(os.cpu_count() or 1))
    parser.add_argument(
        "--force",
        action="store_true",
        help="Delete and rebuild the cache entry when it already exists.",
    )
    parser.add_argument(
        "--build-mate1-helper",
        action="store_true",
        help="Also build pv_mate1_scan against the exported revision sources.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Resolve the revision and print the build plan without writing files.",
    )
    parser.add_argument(
        "--note",
        action="append",
        default=[],
        help="Free-form note written to manifest.json. Repeatable.",
    )
    parser.add_argument(
        "--print-schema",
        action="store_true",
        help="Print the output schema and exit.",
    )
    args = parser.parse_args()

    if args.print_schema:
        print_json(output_schema())
        return 0
    if args.jobs < 1:
        parser.error("--jobs must be positive")

    try:
        commit = resolve_commit(args.revision)
        paths = build_paths(args, commit)
        build_dir = paths["build_dir"]
        worktree = paths["worktree"]
        binary = paths["binary"]
        mate1_helper = paths["mate1_helper"]
        manifest = paths["manifest"]
        build_log = paths["build_log"]
        mate1_helper_build_log = paths["mate1_helper_build_log"]
        assert isinstance(build_dir, Path)
        assert isinstance(worktree, Path)
        assert isinstance(binary, Path)
        assert isinstance(mate1_helper, Path)
        assert isinstance(manifest, Path)
        assert isinstance(build_log, Path)
        assert isinstance(mate1_helper_build_log, Path)

        if args.dry_run:
            print_json(
                manifest_data(
                    args,
                    commit,
                    paths,
                    cached=is_cached(args, paths),
                    dry_run=True,
                    exit_code=None,
                    submodules=submodule_manifest(commit),
                )
            )
            return 0

        if is_cached(args, paths) and not args.force:
            print_json(
                manifest_data(
                    args,
                    commit,
                    paths,
                    cached=True,
                    dry_run=False,
                    exit_code=0,
                    submodules=submodule_manifest(commit),
                )
            )
            return 0

        if build_dir.exists():
            if not args.force and binary.exists() and manifest.exists() and args.build_mate1_helper:
                exit_code = build_missing_mate1_helper(args, paths)
                data = manifest_data(
                    args,
                    commit,
                    paths,
                    cached=False,
                    dry_run=False,
                    exit_code=exit_code,
                    submodules=submodule_manifest(commit),
                )
                manifest.write_text(
                    json.dumps(data, ensure_ascii=False, indent=2) + "\n",
                    encoding="utf-8",
                )
                print_json(data)
                return 0 if exit_code == 0 else 1
            if not args.force:
                raise RuntimeError(f"cache entry already exists: {build_dir}")
            remove_existing_build_dir(build_dir)

        worktree.mkdir(parents=True)
        extract_archive(commit, worktree)
        submodules = extract_submodules(commit, worktree)
        init_export_repo(worktree, commit)
        exit_code = build_engine(args, worktree, build_log)
        data = manifest_data(
            args,
            commit,
            paths,
            cached=False,
            dry_run=False,
            exit_code=exit_code,
            submodules=submodules,
        )
        if exit_code == 0:
            copy_binary(worktree, binary)
            if args.build_mate1_helper:
                exit_code = build_mate1_helper(args, paths)
        manifest.write_text(
            json.dumps(data, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8",
        )
        if exit_code != data["exit_code"]:
            data = manifest_data(
                args,
                commit,
                paths,
                cached=False,
                dry_run=False,
                exit_code=exit_code,
                submodules=submodules,
            )
            manifest.write_text(
                json.dumps(data, ensure_ascii=False, indent=2) + "\n",
                encoding="utf-8",
            )
        print_json(data)
        return 0 if exit_code == 0 else 1
    except RuntimeError as exc:
        print(
            json.dumps(
                {
                    "schema": "build_kh_revision_error",
                    "version": SCHEMA_VERSION,
                    "error": str(exc),
                },
                ensure_ascii=False,
            ),
            file=sys.stderr,
        )
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
