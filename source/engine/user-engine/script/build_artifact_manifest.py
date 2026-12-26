#!/usr/bin/env python3
"""Record and validate successful build artifacts shared between worktrees."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

import normal_engine

MANIFEST_FORMAT = 1
SOURCE_SUBTREE = "source"
BUILD_SPECS = {
    "normal": {
        "artifact_root": Path("obj"),
        "config": Path("obj/.build-config"),
        "target": Path("source/kh-usi-engine"),
        "stamp": Path("obj/.build-success"),
    },
    "test": {
        "artifact_root": Path("test_obj"),
        "config": Path("test_obj/source/engine/user-engine/tests/.build-config"),
        "target": Path("source/engine/user-engine/kh-test"),
        "stamp": Path("test_obj/source/engine/user-engine/tests/.build-success"),
    },
    # script/build_pgo.py（make pgo）が作る PGO 版。中間物は obj/pgo/、実行ファイルは source/ に置く。
    "pgo": {
        "artifact_root": Path("obj/pgo"),
        "config": Path("obj/pgo/use/.build-config"),
        "target": Path("source/kh-usi-engine-pgo"),
        "stamp": Path("obj/pgo/.build-success"),
    },
    # 以下は検査成功stamp（--validate で確かめる）。buildの成否ではなく、
    # 該当する検査が最後まで通ったことを、検査対象のbinaryと作業ツリーの source/ に結び付けて記録する。
    # make test-slow（重いgtest）。binaryは make test と同じ。
    "slow": {
        "artifact_root": Path("test_obj"),
        "config": Path("test_obj/source/engine/user-engine/tests/.build-config"),
        "target": Path("source/engine/user-engine/kh-test"),
        "stamp": Path("test_obj/source/engine/user-engine/tests/.slow-success"),
    },
    # make test-pv-regressions（通常engineで回帰局面を流す）。
    "pv-regressions": {
        "artifact_root": Path("obj"),
        "config": Path("obj/.build-config"),
        "target": Path("source/kh-usi-engine"),
        "stamp": Path("obj/.pv-regressions-success"),
    },
    # make test SANITIZE=thread（ThreadSanitizer付きのgtestとPythonテスト）。
    "tsan": {
        "artifact_root": Path("test_obj/sanitize-thread"),
        "config": Path("test_obj/sanitize-thread/source/engine/user-engine/tests/.build-config"),
        "target": Path("source/engine/user-engine/kh-test-tsan"),
        "stamp": Path("test_obj/sanitize-thread/source/engine/user-engine/tests/.build-success"),
    },
}

# 検査stampを書く種別と、それぞれが検査を省く環境変数。省いた実行のstampは skipped_checks に記録し、
# 全件の検査と区別できるようにする。
CHECK_ENV_OVERRIDES = {
    "test": ("KH_ALLOW_NO_ENGINE", "KH_USI_ENGINE"),
    "tsan": ("KH_ALLOW_NO_ENGINE", "KH_USI_ENGINE"),
    "slow": ("KH_ALLOW_NO_ENGINE", "KH_USI_ENGINE"),
    "pv-regressions": (),
}


class ManifestError(RuntimeError):
    """A build success manifest is missing or does not match its artifacts."""


def run_git(repo: Path, *args: str) -> str:
    result = subprocess.run(
        ["git", "-C", str(repo), *args],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if result.returncode != 0:
        detail = result.stderr.strip() or result.stdout.strip()
        raise ManifestError(f"Git情報を確認できない: {detail}")
    return result.stdout.strip()


def working_tree_hash(repo: Path, subtree: str = SOURCE_SUBTREE) -> str:
    """作業ツリー（未コミット変更とgit管理外の未無視ファイルを含む）の subtree のtree hashを返す。

    一時indexにHEADを読み込み、subtreeを `git add -A` して `git write-tree --prefix` する。
    実indexには触れない。HEADのsubtreeがcommit済みと同じなら `git rev-parse HEAD:<subtree>` に一致する。
    """
    with tempfile.TemporaryDirectory(prefix="kh-tree-hash-") as directory:
        # 新規objectは一時dirへ書き、共通のobjects（読取専用のことがある）はalternateとして読むだけにする。
        objects = Path(run_git(repo, "rev-parse", "--path-format=absolute", "--git-path", "objects"))
        temp_objects = Path(directory) / "objects"
        temp_objects.mkdir()
        alternates = os.pathsep.join(
            [str(objects), *filter(None, os.environ.get("GIT_ALTERNATE_OBJECT_DIRECTORIES", "").split(os.pathsep))]
        )
        env = {
            **os.environ,
            "GIT_INDEX_FILE": str(Path(directory) / "index"),
            "GIT_OBJECT_DIRECTORY": str(temp_objects),
            "GIT_ALTERNATE_OBJECT_DIRECTORIES": alternates,
        }

        def git(*args: str) -> str:
            result = subprocess.run(
                ["git", "-C", str(repo), *args],
                check=False,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            if result.returncode != 0:
                detail = result.stderr.strip() or result.stdout.strip()
                raise ManifestError(f"作業ツリーのtree hashを計算できない: {detail}")
            return result.stdout.strip()

        git("read-tree", "HEAD")
        git("add", "-A", "--", subtree)
        return git("write-tree", f"--prefix={subtree}/")


def committed_tree_hash(repo: Path, commit: str, subtree: str = SOURCE_SUBTREE) -> str:
    """commit の subtree のtree hash。"""
    return run_git(repo, "rev-parse", f"{commit}:{subtree}")


def skipped_checks(kind: str, env: dict[str, str] | None = None) -> list[str]:
    """検査を省く環境変数が指定されていれば、その名前を返す。"""
    env = os.environ if env is None else env
    skipped = []
    for name in CHECK_ENV_OVERRIDES.get(kind, ()):
        value = env.get(name, "")
        if (name == "KH_ALLOW_NO_ENGINE" and value == "1") or (name != "KH_ALLOW_NO_ENGINE" and value):
            skipped.append(name)
    return skipped


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    try:
        with path.open("rb") as stream:
            for chunk in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(chunk)
    except OSError as error:
        raise ManifestError(f"build成果物を読み込めない: {path}: {error}") from error
    return digest.hexdigest()


def target_path(repo: Path, kind: str) -> Path:
    """Windows の make は実行ファイルに .exe を付ける。素の名前が無く .exe があるときだけ .exe を使う。"""
    target = repo / spec_for(kind)["target"]
    exe = target.with_name(target.name + ".exe")
    return exe if not target.is_file() and exe.is_file() else target


def spec_for(kind: str) -> dict[str, Path]:
    try:
        return BUILD_SPECS[kind]
    except KeyError as error:
        raise ManifestError(f"未知のbuild種別: {kind}") from error


def manifest_path(repo: Path, kind: str) -> Path:
    return repo / spec_for(kind)["stamp"]


def reject_fixture_as_normal(repo: Path, kind: str, target: Path) -> None:
    """旧fixture buildが通常binaryへ公開した状態を、通常成功と誤認しない。"""
    if kind not in ("normal", "pv-regressions") or not target.is_file():
        return
    generated = repo / "obj/pv-fixture-provenance"
    fixture = generated / "engine"
    known = {sha256(fixture)} if fixture.is_file() else set()
    try:
        previous = json.loads((generated / "last-build.json").read_text(encoding="utf-8"))
        if isinstance(previous, dict) and isinstance(previous.get("binary_sha256"), str):
            known.add(previous["binary_sha256"])
    except (OSError, ValueError):
        pass
    if sha256(target) in known:
        raise ManifestError("通常binaryがfixture用と一致する。通常targetを退避し、通常buildを再実行する")


def expected_fields(repo: Path, kind: str) -> dict[str, Any]:
    spec = spec_for(kind)
    return {
        "format": MANIFEST_FORMAT,
        "kind": kind,
        "artifact_root": spec["artifact_root"].as_posix(),
        "config": spec["config"].as_posix(),
        "target": spec["target"].as_posix(),
        "head": run_git(repo, "rev-parse", "HEAD"),
        "source_tree": working_tree_hash(repo),
        "config_sha256": sha256(repo / spec["config"]),
        "target_sha256": sha256(target_path(repo, kind)),
        "pgo": kind == "pgo",
    }


def validate_manifest(repo: Path, kind: str) -> dict[str, Any]:
    spec = spec_for(kind)
    stamp = repo / spec["stamp"]
    config = repo / spec["config"]
    target = target_path(repo, kind)
    if not stamp.is_file():
        raise ManifestError(f"build成功stampがない: {stamp}")
    if not config.is_file():
        raise ManifestError(f"build設定stampがない: {config}")
    if not target.is_file():
        raise ManifestError(f"build対象がない: {target}")
    reject_fixture_as_normal(repo, kind, target)
    try:
        manifest: dict[str, Any] = json.loads(stamp.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise ManifestError(f"build成功stampを読めない: {stamp}: {error}") from error
    if not isinstance(manifest, dict):
        raise ManifestError(f"build成功stampの形式が不正: {stamp}")

    expected = expected_fields(repo, kind)
    for key, value in expected.items():
        # pgo 欄を持たない旧stampは、PGOなしの通常build/testとして扱う。
        if manifest.get(key, False if key == "pgo" else None) != value:
            if key == "source_tree":
                raise ManifestError(
                    f"build成功stampが作業ツリーのsource/と一致しない（stamp作成後に変更した、または旧形式のstamp）: {stamp}"
                )
            raise ManifestError(f"build成功stampが成果物と一致しない: {stamp}: {key}")
    return manifest


def check_engine_fresh(repo: Path, kind: str) -> None:
    target = target_path(repo, kind)
    if not target.is_file():
        raise ManifestError(f"build対象がない: {target}")
    newest = normal_engine.newest_engine_input(repo)
    if newest is not None and newest[0] > target.stat().st_mtime:
        raise ManifestError(
            f"通常engineがソースより古い（{newest[1]} が新しい）。build し直して検査をやり直す: {target}"
        )


def write_manifest(repo: Path, kind: str) -> Path:
    spec = spec_for(kind)
    config = repo / spec["config"]
    target = target_path(repo, kind)
    artifact_root = repo / spec["artifact_root"]
    if not artifact_root.is_dir():
        raise ManifestError(f"build成果物ディレクトリがない: {artifact_root}")
    if not config.is_file() or not target.is_file():
        raise ManifestError(f"build成果物が揃っていない: {kind}")
    reject_fixture_as_normal(repo, kind, target)

    if kind == "pv-regressions":
        check_engine_fresh(repo, kind)
    manifest = expected_fields(repo, kind)
    if kind in CHECK_ENV_OVERRIDES:
        manifest["skipped_checks"] = skipped_checks(kind)

    stamp = repo / spec["stamp"]
    stamp.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w",
            encoding="utf-8",
            dir=stamp.parent,
            prefix=f".{stamp.name}.",
            delete=False,
        ) as stream:
            temporary = Path(stream.name)
            json.dump(manifest, stream, ensure_ascii=False, sort_keys=True)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, stamp)
    except OSError as error:
        raise ManifestError(f"build成功stampを書けない: {stamp}: {error}") from error
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
    return stamp


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="worktree間で再利用するbuild成功stampを管理する")
    parser.add_argument("--kind", choices=sorted(BUILD_SPECS), required=True, help="build種別")
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--write", action="store_true", help="現在のbuild成果物からstampを生成する")
    action.add_argument("--validate", action="store_true", help="stampとbuild成果物の一致を検証する")
    action.add_argument("--check-fresh", action="store_true", help="engineがソースより古くないか確かめる")
    action.add_argument("--remove", action="store_true", help="stampを削除する（検査の開始時に古いstampを残さない）")
    action.add_argument("--print-schema", action="store_true", help="stampのJSON schema情報を表示する")
    return parser.parse_args()


def inside_git_work_tree(path: Path) -> bool:
    result = subprocess.run(
        ["git", "-C", str(path), "rev-parse", "--is-inside-work-tree"],
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    return result.returncode == 0 and result.stdout.strip() == "true"


def main() -> int:
    args = parse_args()
    try:
        if args.write and not inside_git_work_tree(Path.cwd()):
            # git archive 展開先など Git 管理外のソースは tree hash を作れないので、成功記録を書かない。
            print("note: Git管理外のため、build成功stampを書かない", file=sys.stderr)
            return 0
        repo = Path(run_git(Path.cwd(), "rev-parse", "--show-toplevel")).resolve()
        if args.print_schema:
            print(json.dumps({"format": MANIFEST_FORMAT, "kinds": sorted(BUILD_SPECS)}, ensure_ascii=False))
        elif args.write:
            print(write_manifest(repo, args.kind))
        elif args.check_fresh:
            check_engine_fresh(repo, args.kind)
        elif args.remove:
            manifest_path(repo, args.kind).unlink(missing_ok=True)
        else:
            validate_manifest(repo, args.kind)
            print(f"valid: {manifest_path(repo, args.kind)}")
    except ManifestError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
