#!/usr/bin/env python3

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import check_hooks_installed
import normal_engine
from build_artifact_manifest import ManifestError, validate_manifest

ARTIFACTS = (
    Path("obj"),
    Path("test_obj"),
    Path("source/kh-usi-engine"),
    Path("source/engine/user-engine/kh-test"),
)
ENGINE, KH_TEST = ARTIFACTS[2:]
TEST_MAKEFILE = "source/engine/user-engine/Makefile"
CONFIG_STAMPS = (
    Path("obj/.build-config"),
    Path("test_obj/source/engine/user-engine/tests/.build-config"),
)
SUCCESS_STAMPS = (
    Path("obj/.build-success"),
    Path("test_obj/source/engine/user-engine/tests/.build-success"),
)
BUILD_SUBMODULES = (
    "third-party/googletest",
    "third-party/saturation_arithmetic",
)
BUILD_INPUTS = ("source", *BUILD_SUBMODULES)


class CopyError(RuntimeError):
    pass


def run_git(worktree: Path, *args: str) -> str:
    result = subprocess.run(
        ["git", "-C", str(worktree), *args],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if result.returncode != 0:
        detail = result.stderr.strip() or result.stdout.strip()
        raise CopyError(f"Git worktreeを確認できない: {worktree}: {detail}")
    return result.stdout.strip()


def worktree_root(path: Path) -> Path:
    return Path(run_git(path, "rev-parse", "--show-toplevel")).resolve()


def common_git_dir(worktree: Path) -> Path:
    common_dir = Path(run_git(worktree, "rev-parse", "--git-common-dir"))
    if not common_dir.is_absolute():
        common_dir = worktree / common_dir
    return common_dir.resolve()


def ensure_clean_build_inputs(worktree: Path) -> None:
    status = run_git(
        worktree,
        "status",
        "--porcelain",
        "--untracked-files=all",
        "--",
        *BUILD_INPUTS,
    )
    if status:
        raise CopyError(f"build入力に未コミット変更がある: {worktree}\n{status}")


def uninitialized_build_submodules(worktree: Path) -> list[str]:
    status = run_git(worktree, "submodule", "status", "--", *BUILD_SUBMODULES)
    return [line.split()[1] for line in status.splitlines() if line.startswith("-")]


def listed_worktrees(worktree: Path) -> tuple[Path, ...]:
    output = run_git(worktree, "worktree", "list", "--porcelain", "-z")
    return tuple(
        Path(field.removeprefix("worktree ")).resolve() for field in output.split("\0") if field.startswith("worktree ")
    )


def missing_artifacts(worktree: Path) -> list[str]:
    return [str(path) for path in (*ARTIFACTS, *CONFIG_STAMPS, *SUCCESS_STAMPS) if not (worktree / path).exists()]


def validate_build_success(worktree: Path) -> None:
    for kind in ("normal", "test"):
        try:
            validate_manifest(worktree, kind)
        except ManifestError as error:
            raise CopyError(str(error)) from error
    ensure_binary_not_older_than_inputs(worktree)


def ensure_binary_not_older_than_inputs(worktree: Path) -> None:
    """stampのheadとsource treeが一致しても、binaryが新しいbuild入力より古ければbuild前のbinaryとみなす。

    stampだけを書き直した(buildせずに--writeした)場合に、古いbinaryを写さないための検査。
    """
    newest_inputs = {
        ENGINE: normal_engine.newest_engine_input(worktree),
        KH_TEST: normal_engine.newest_build_input(worktree),
    }
    for relative_path, newest in newest_inputs.items():
        target = worktree / relative_path
        if newest is not None and target.is_file() and target.stat().st_mtime < newest[0]:
            raise CopyError(f"コピー元のbuild成果物がbuild入力より古い(build後に{newest[1]}が更新された): {target}")


def ancestor_distance(source: Path, destination: Path) -> int | None:
    """sourceのHEADがdestinationのHEADの祖先なら、その間のcommit数を返す。祖先でなければNone。"""
    source_head = run_git(source, "rev-parse", "HEAD")
    destination_head = run_git(destination, "rev-parse", "HEAD")
    if source_head == destination_head:
        return 0
    result = subprocess.run(
        ["git", "-C", str(destination), "merge-base", "--is-ancestor", source_head, destination_head],
        check=False,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if result.returncode != 0:
        return None
    return int(run_git(destination, "rev-list", "--count", f"{source_head}..{destination_head}"))


def changed_build_inputs(source: Path, destination: Path) -> list[str]:
    """sourceのHEADからdestinationのHEADまでに変更されたbuild入力のパスを返す。"""
    output = run_git(
        destination,
        "diff",
        "--name-only",
        "-z",
        "--no-renames",
        run_git(source, "rev-parse", "HEAD"),
        run_git(destination, "rev-parse", "HEAD"),
        "--",
        *BUILD_INPUTS,
    )
    return [path for path in output.split("\0") if path]


def ensure_reusable_ancestor(source: Path, destination: Path) -> int:
    distance = ancestor_distance(source, destination)
    if distance is None:
        raise CopyError("コピー元のHEADがコピー先のHEADの祖先ではない")
    for path in changed_build_inputs(source, destination):
        if path in BUILD_SUBMODULES:
            raise CopyError(f"祖先との間でbuild用submoduleが変更されている: {path}")
    return distance


def stale_binaries(changed_inputs: tuple[str, ...]) -> tuple[Path, ...]:
    """コピー元との差分がcompile結果を変えるため、コピー先のHEADとは異なる実行ファイルを返す。"""
    compiled = [
        path
        for path in changed_inputs
        if path == TEST_MAKEFILE
        or path in normal_engine.BUILD_MAKEFILES
        or Path(path).suffix in normal_engine.BUILD_SUFFIXES
    ]
    test_only = "source/engine/user-engine/tests/"
    engine_ignored = normal_engine.IGNORED_PREFIXES
    test_ignored = tuple(prefix for prefix in engine_ignored if prefix != test_only)
    stale = []
    if any(path != TEST_MAKEFILE and not path.startswith(engine_ignored) for path in compiled):
        stale.append(ENGINE)
    if any(not path.startswith(test_ignored) for path in compiled):
        stale.append(KH_TEST)
    return tuple(stale)


def find_compatible_source(destination: Path) -> Path | None:
    best: tuple[int, Path] | None = None
    for candidate in listed_worktrees(destination):
        if candidate == destination or not candidate.is_dir():
            continue
        try:
            distance = ensure_reusable_ancestor(candidate, destination)
            ensure_clean_build_inputs(candidate)
            validate_build_success(candidate)
        except CopyError:
            continue
        if missing_artifacts(candidate):
            continue
        if best is None or distance < best[0]:
            best = (distance, candidate)
    return best[1] if best else None


def select_automatic_copy(destination: Path) -> tuple[Path | None, Path, str | None]:
    destination = worktree_root(destination)
    existing = [str(path) for path in ARTIFACTS if (destination / path).exists()]
    if existing:
        return None, destination, "コピー先にbuild成果物がすでにある: " + ", ".join(existing)
    try:
        ensure_clean_build_inputs(destination)
    except CopyError as error:
        return None, destination, str(error)

    source = find_compatible_source(destination)
    if source is None:
        return None, destination, "同じHEADまたは祖先HEADのworktreeに再利用可能なbuild成果物がない"
    return source, destination, None


def validate(source: Path, destination: Path) -> tuple[Path, Path]:
    source = worktree_root(source)
    destination = worktree_root(destination)
    if source == destination:
        raise CopyError("コピー元とコピー先に同じworktreeは指定できない")
    if common_git_dir(source) != common_git_dir(destination):
        raise CopyError("コピー元とコピー先は同じrepositoryのworktreeでなければならない")
    ensure_reusable_ancestor(source, destination)

    ensure_clean_build_inputs(source)
    ensure_clean_build_inputs(destination)
    validate_build_success(source)

    missing = missing_artifacts(source)
    if missing:
        raise CopyError("コピー元にbuild成果物がない: " + ", ".join(missing))
    existing = [str(path) for path in ARTIFACTS if (destination / path).exists()]
    if existing:
        raise CopyError("コピー先にbuild成果物がすでにある: " + ", ".join(existing))
    return source, destination


def copy_command() -> list[str]:
    if sys.platform == "darwin":
        # BSD cp does not support GNU long options. -c clones files on APFS.
        return ["cp", "-ac"]
    return ["cp", "--archive", "--reflink=auto"]


def copy_artifacts(source: Path, destination: Path, artifacts: tuple[Path, ...]) -> None:
    staging = Path(tempfile.mkdtemp(prefix=".copy-build-artifacts-", dir=destination))
    try:
        for relative_path in artifacts:
            staged_path = staging / relative_path
            staged_path.parent.mkdir(parents=True, exist_ok=True)
            subprocess.run(
                [
                    *copy_command(),
                    str(source / relative_path),
                    str(staged_path),
                ],
                check=True,
            )
        for relative_path in artifacts:
            destination_path = destination / relative_path
            destination_path.parent.mkdir(parents=True, exist_ok=True)
            os.rename(staging / relative_path, destination_path)
    except (OSError, subprocess.CalledProcessError) as error:
        raise CopyError(f"build成果物をコピーできない: {error}") from error
    finally:
        shutil.rmtree(staging, ignore_errors=True)


def retime_artifacts(destination: Path, changed_inputs: tuple[str, ...] = ()) -> None:
    base_time = time.time_ns()
    for relative_path in BUILD_INPUTS:
        for path in (destination / relative_path).rglob("*"):
            if path.is_file():
                base_time = max(base_time, path.stat().st_mtime_ns + 1)
    for path in CONFIG_STAMPS:
        os.utime(destination / path, ns=(base_time, base_time))

    object_time = base_time + 1
    archive_time = base_time + 2
    for root in (destination / "obj", destination / "test_obj"):
        for path in root.rglob("*"):
            if path.suffix in {".o", ".d"}:
                os.utime(path, ns=(object_time, object_time))
            elif path.suffix == ".a":
                os.utime(path, ns=(archive_time, archive_time))

    target_time = base_time + 3
    for path in ARTIFACTS[2:]:
        if (destination / path).exists():
            os.utime(destination / path, ns=(target_time, target_time))

    # 祖先HEADからの差分は成果物より新しくして、makeに再buildさせる。
    changed_time = base_time + 4
    for relative_path in changed_inputs:
        path = destination / relative_path
        if path.is_file():
            os.utime(path, ns=(changed_time, changed_time))


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="linked worktreeへbuild成果物をコピーする")
    parser.add_argument(
        "--auto-source",
        action="store_true",
        help="同じHEADまたは最も近い祖先HEADのworktreeからコピー元を自動選択する",
    )
    parser.add_argument("source", nargs="?", type=Path, help="コピー元worktree")
    parser.add_argument("destination", nargs="?", type=Path, help="コピー先worktree")
    args = parser.parse_args()
    if args.auto_source:
        if args.source is not None or args.destination is not None:
            parser.error("--auto-sourceとworktreeの位置引数は同時に指定できない")
        args.destination = Path.cwd()
    else:
        if args.source is None or args.destination is None:
            parser.error("コピー元worktreeとコピー先worktreeを指定する")
    return args


def main() -> int:
    args = parse_args()
    if args.auto_source and check_hooks_installed.main() != 0:
        return 1
    try:
        if args.auto_source:
            source, destination, skip_reason = select_automatic_copy(args.destination)
            if skip_reason is not None:
                print(f"build成果物のコピーを省略した: {skip_reason}")
                missing = uninitialized_build_submodules(destination)
                if missing:
                    print(
                        "buildに必要なsubmoduleが未初期化である。次を実行する: "
                        f"git submodule update --init {' '.join(missing)}"
                    )
                return 0
            assert source is not None
        else:
            source, destination = args.source, args.destination
        source, destination = validate(source, destination)
        changed_inputs = tuple(changed_build_inputs(source, destination))
        stale = stale_binaries(changed_inputs)
        copy_artifacts(source, destination, tuple(path for path in ARTIFACTS if path not in stale))
        retime_artifacts(destination, changed_inputs)
    except CopyError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(f"build成果物をコピーした: {source} -> {destination}")
    if stale:
        print(
            "コピー元とbuild入力が異なるため、次の実行ファイルは写していない。使う前にbuildする: "
            + ", ".join(str(path) for path in stale)
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
