#!/usr/bin/env python3
"""build の artifact を配布用のバイナリごとの zip にまとめ、release の本文を組み立てる。

  python3 script/package_release.py --tag kh-v2.0.0 --repository owner/repo \\
      --artifacts artifacts --out dist --body release-body.md [--with-brand]

--artifacts は download-artifact の merge-multiple で平坦に集めたディレクトリを指す。
--with-brand を付けたときだけ、ロゴ類(バナー・アイコン・その利用条件)を各 zip に入れる。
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
BRAND = ROOT / "assets/brand"
# zip 内の名前 -> 元のファイル。ロゴ類は MIT・GPLv3 の対象外で、assets/brand/LICENSE に従う。
BRAND_ENTRIES = {
    "banner.png": BRAND / "banner-640x360.png",
    "KomoringHeights.ico": BRAND / "icon.ico",
    "LICENSE-brand.txt": BRAND / "LICENSE",
}

TAG_PREFIX = "kh-v"
WASM_ARCHIVE = "KomoringHeights-wasm.zip"
ANDROID_BINARY = "KomoringHeights-android-arm64-v8a"
DESKTOP_BINARY = re.compile(r"KomoringHeights-(?:(?:linux|mac)-[A-Z0-9]+|windows-[A-Z0-9]+\.exe)")
# rc と正式版でリリースノートを共通にするため、rc の断り書きは版名から足す。
RC_WARNING = """> [!WARNING]
> これは {base} のリリース候補版（rc）です。正式版ではないため、不具合や不安定な動作が残っている可能性があります。
>
> This is a release candidate for {base}. It is not a final release and may still contain bugs.

"""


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


def package(artifacts: Path, out: Path, version: str, with_brand: bool = False) -> list[Path]:
    files = {path.name: path for path in artifacts.iterdir() if path.is_file()}
    out.mkdir(parents=True, exist_ok=True)
    license_text = LICENSE_PATH.read_bytes()
    brand = {name: path.read_bytes() for name, path in BRAND_ENTRIES.items()} if with_brand else {}
    archives = []

    def add_common(archive: zipfile.ZipFile) -> None:
        add_entry(archive, LICENSE_PATH.name, license_text)
        for name, data in brand.items():
            add_entry(archive, name, data)

    wasm = files.pop(WASM_ARCHIVE, None)
    if wasm:
        target = out / f"KomoringHeights-{version}-wasm.zip"
        with zipfile.ZipFile(wasm) as source, zipfile.ZipFile(target, "w") as archive:
            for name in source.namelist():
                if name != LICENSE_PATH.name and name not in BRAND_ENTRIES:
                    add_entry(archive, name, source.read(name))
            add_common(archive)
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
            add_common(archive)
        archives.append(target)

    if files:
        raise PackageError(f"配布物として扱えないファイルがある: {', '.join(sorted(files))}")
    if not archives:
        raise PackageError(f"配布物がない: {artifacts}")
    return archives


def build_body(tag: str, repository: str) -> str:
    version = version_of(tag)
    base, rc, _ = version.partition("-rc.")
    warning = RC_WARNING.format(base=base) if rc else ""
    guide = GUIDE_PATH.read_text(encoding="utf-8")
    values = {"{version}": version, "{tag}": tag, "{repository}": repository}
    for key, value in values.items():
        guide = guide.replace(key, value)
    return f"{warning}{NOTE_PATH.read_text(encoding='utf-8').rstrip()}\n\n{guide}"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--tag", required=True)
    parser.add_argument("--repository", required=True, help="ソースの所在に使う owner/repo")
    parser.add_argument("--artifacts", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path, help="zip の出力先")
    parser.add_argument("--body", required=True, type=Path, help="本文の出力先")
    parser.add_argument("--with-brand", action="store_true", help="ロゴ類を各 zip に入れる")
    args = parser.parse_args()
    try:
        archives = package(args.artifacts, args.out, version_of(args.tag), args.with_brand)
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
