#!/usr/bin/env python3
"""build の artifact を配布用のバイナリごとの zip にまとめ、release の本文を組み立てる。

  python3 script/package_release.py --tag kh-v2.0.0 --repository owner/repo \\
      --artifacts artifacts --out dist --body release-body.md

--artifacts は download-artifact の merge-multiple で平坦に集めたディレクトリを指す。
"""

from __future__ import annotations

import argparse
import re
import time
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DOCS = ROOT / "source/engine/user-engine/docs"
NOTE_PATH = DOCS / "ReleaseNote.md"
GUIDE_PATH = DOCS / "dev/distribution/download-guide.md"
LICENSE_PATH = ROOT / "Copying.txt"

TAG_PREFIX = "kh-v"
WASM_ARCHIVE = "KomoringHeights-wasm.zip"
ANDROID_BINARY = "KomoringHeights-android-arm64-v8a"
DESKTOP_BINARY = re.compile(r"KomoringHeights-(?:(?:linux|mac)-[A-Z0-9]+|windows-[A-Z0-9]+\.exe)")


class PackageError(Exception):
    pass


def version_of(tag: str) -> str:
    if not tag.startswith(TAG_PREFIX) or tag == TAG_PREFIX:
        raise PackageError(f"release の tag ではない: {tag}")
    return tag[len(TAG_PREFIX) :]


def add_entry(archive: zipfile.ZipFile, name: str, data: bytes, mode: int = 0o644) -> None:
    info = zipfile.ZipInfo(name, date_time=time.localtime()[:6])
    info.compress_type = zipfile.ZIP_DEFLATED
    info.external_attr = (0o100000 | mode) << 16
    archive.writestr(info, data)


def package(artifacts: Path, out: Path, version: str) -> list[Path]:
    files = {path.name: path for path in artifacts.iterdir() if path.is_file()}
    out.mkdir(parents=True, exist_ok=True)
    license_text = LICENSE_PATH.read_bytes()
    archives = []

    wasm = files.pop(WASM_ARCHIVE, None)
    if wasm:
        target = out / f"KomoringHeights-{version}-wasm.zip"
        with zipfile.ZipFile(wasm) as source, zipfile.ZipFile(target, "w") as archive:
            for name in source.namelist():
                if name != LICENSE_PATH.name:
                    add_entry(archive, name, source.read(name))
            add_entry(archive, LICENSE_PATH.name, license_text)
        archives.append(target)

    binaries = [name for name in sorted(files) if name == ANDROID_BINARY or DESKTOP_BINARY.fullmatch(name)]
    for name in binaries:
        stem = name.removesuffix(".exe")
        target = out / f"{stem.replace('KomoringHeights-', f'KomoringHeights-{version}-', 1)}.zip"
        binary = files.pop(name)
        translation = None
        if name != ANDROID_BINARY:
            translation = files.pop(f"{stem}_ja.txt", None)
            if not translation:
                raise PackageError(f"{name} の {stem}_ja.txt がない")
        with zipfile.ZipFile(target, "w") as archive:
            # artifact の受け渡しで実行権限が落ちるため、zip 側で付け直す。
            add_entry(archive, name, binary.read_bytes(), 0o755)
            if translation:
                add_entry(archive, translation.name, translation.read_bytes())
            add_entry(archive, LICENSE_PATH.name, license_text)
        archives.append(target)

    if files:
        raise PackageError(f"配布物として扱えないファイルがある: {', '.join(sorted(files))}")
    if not archives:
        raise PackageError(f"配布物がない: {artifacts}")
    return archives


def build_body(tag: str, repository: str) -> str:
    guide = GUIDE_PATH.read_text(encoding="utf-8")
    values = {"{version}": version_of(tag), "{tag}": tag, "{repository}": repository}
    for key, value in values.items():
        guide = guide.replace(key, value)
    return f"{NOTE_PATH.read_text(encoding='utf-8').rstrip()}\n\n{guide}"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--tag", required=True)
    parser.add_argument("--repository", required=True, help="ソースの所在に使う owner/repo")
    parser.add_argument("--artifacts", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path, help="zip の出力先")
    parser.add_argument("--body", required=True, type=Path, help="本文の出力先")
    args = parser.parse_args()
    try:
        archives = package(args.artifacts, args.out, version_of(args.tag))
    except PackageError as error:
        print(f"package_release: {error}")
        return 1
    args.body.write_text(build_body(args.tag, args.repository), encoding="utf-8")
    for path in archives:
        with zipfile.ZipFile(path) as archive:
            print(f"{path.name}: {', '.join(archive.namelist())}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
