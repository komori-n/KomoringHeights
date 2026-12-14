#!/usr/bin/env python3
"""ENGINE_VERSION を書き換えて commit とローカルのタグ dev-v<版> を作る。push はしない。

bump_version.py 2.0.0-rc.1 [--dry-run]
bump_version.py --check-tag kh-v2.0.0-rc.1   タグ名と ENGINE_VERSION の一致を検査する(release CI 用)
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

CONFIG_PATH = "source/config.h"
TAG_PREFIX = "kh-v"
# kh-v<版> は配布する commit のタグなので、版上げの commit には別の名前を付ける。
BUMP_TAG_PREFIX = "dev-v"
_NUMBER = r"(?:0|[1-9][0-9]*)"
VERSION = re.compile(rf"{_NUMBER}\.{_NUMBER}\.{_NUMBER}(?:-rc\.[1-9][0-9]*)?")
ENGINE_VERSION = re.compile(rb'^(#define[ \t]+ENGINE_VERSION[ \t]+")([^"\r\n]*)(")', re.MULTILINE)


class BumpError(Exception):
    pass


def check_version_format(version: str) -> None:
    if not VERSION.fullmatch(version):
        raise BumpError(f"版は X.Y.Z か X.Y.Z-rc.N(N は 1 以上)で指定してください: {version!r}")


def read_engine_version(config: bytes) -> str:
    matches = ENGINE_VERSION.findall(config)
    if len(matches) != 1:
        raise BumpError(f"{CONFIG_PATH} の ENGINE_VERSION の定義が1つではありません: {len(matches)} 件")
    return matches[0][1].decode()


def replace_engine_version(config: bytes, version: str) -> bytes:
    return ENGINE_VERSION.sub(lambda m: m[1] + version.encode() + m[3], config)


def check_tag(tag: str, config: bytes) -> None:
    if not tag.startswith(TAG_PREFIX):
        raise BumpError(f"タグ名が {TAG_PREFIX} で始まりません: {tag!r}")
    version = tag.removeprefix(TAG_PREFIX)
    check_version_format(version)
    engine_version = read_engine_version(config)
    if version != engine_version:
        raise BumpError(f"タグ {tag} と ENGINE_VERSION {engine_version!r} が一致しません")


def git(root: Path, *args: str) -> str:
    return subprocess.run(["git", *args], cwd=root, check=True, capture_output=True, text=True).stdout


def bump(root: Path, version: str, dry_run: bool) -> None:
    check_version_format(version)
    tag = BUMP_TAG_PREFIX + version
    if git(root, "status", "--porcelain", "--untracked-files=normal"):
        raise BumpError("作業ツリーに未コミットの変更か未追跡のファイルがあります")
    if git(root, "tag", "--list", tag):
        raise BumpError(f"タグ {tag} は既にあります")

    config_path = root / CONFIG_PATH
    original = config_path.read_bytes()
    current = read_engine_version(original)
    if current == version:
        raise BumpError(f"ENGINE_VERSION は既に {version} です")

    subject = f"chore: bump version ({version})"
    if dry_run:
        print(f"ENGINE_VERSION: {current} -> {version}")
        print(f"commit: {subject}")
        print(f"tag: {tag}")
        return

    try:
        config_path.write_bytes(replace_engine_version(original, version))
        # hook の出力を見せるため capture しない。
        subprocess.run(["git", "commit", "-m", subject, "--", CONFIG_PATH], cwd=root, check=True)
    except BaseException:
        git(root, "reset", "-q", "--", CONFIG_PATH)
        config_path.write_bytes(original)
        raise

    try:
        git(root, "tag", "-a", tag, "-m", f"KomoringHeights {version}")
    except BaseException:
        git(root, "reset", "-q", "--keep", "HEAD~1")
        raise
    print(f"{tag} を作りました(push はしていません)")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument("version", nargs="?")
    target.add_argument("--check-tag", metavar="TAG")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args(argv)

    try:
        root = Path(git(Path.cwd(), "rev-parse", "--show-toplevel").rstrip("\n"))
        if args.check_tag is not None:
            check_tag(args.check_tag, (root / CONFIG_PATH).read_bytes())
        else:
            bump(root, args.version, args.dry_run)
    except BumpError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    except subprocess.CalledProcessError as e:
        print(f"error: {' '.join(e.cmd[:2])} が失敗しました\n{e.stderr or ''}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
