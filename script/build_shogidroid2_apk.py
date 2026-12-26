#!/usr/bin/env python3
"""ShogiDroid2 の外部エンジン(OEX エンジン)として入れる APK を作る。Gradle は使わない。

  python3 script/build_shogidroid2_apk.py [--abi arm64-v8a[,x86_64]] [--package <名前>]
      [--pgo-profile kh.profdata] [--debug-sign] [--with-brand] [--out build/shogidroid2]

出力は release 用の鍵で署名しない `KomoringHeights-<版>-shogidroid2-unsigned.apk`。
--debug-sign を付けると、実機の確認用に debug 鍵で署名した `...-debug.apk` も作る。
release 用の署名は、手元の鍵で script/sign_shogidroid2_apk.py を使って行う。手順は
source/engine/user-engine/docs/dev/distribution/shogidroid2.md にある。

要るもの: NDK(ndk-build)、Android SDK の build-tools(aapt2, d8, zipalign, apksigner)と platforms、
jdk.compiler module を含む Java 17 以降。SDK は --sdk、ANDROID_HOME、~/android/sdk の順に探す。
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path
from xml.sax.saxutils import quoteattr

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "source/engine/user-engine/script"))
from job_limit import cap_jobs

ROOT = Path(__file__).resolve().parents[1]
PROJECT = ROOT / "android/shogidroid2"
CONFIG_PATH = ROOT / "source/config.h"
LICENSE_PATH = ROOT / "Copying.txt"
ICON_PATH = ROOT / "assets/brand/icon.ico"

# 公開後に変えると既存の install から更新できなくなる。候補と理由は shogidroid2.md にある。
DEFAULT_PACKAGE = "io.github.komori_n.komoringheights"
ENGINE_NAME = "KomoringHeights"
LIBRARY_NAME = "libKomoringHeights.so"
# ShogiDroid2 1.0.5 と OEXEngine のテンプレートの minSdk に合わせる。
MIN_SDK = 24
# 手元と CI で同じ物を使う。変えるときは .github/workflows/build.yml が取る zip もそろえる。
BUILD_TOOLS_VERSION = "36.0.0"
TARGET_SDK = 36
SUPPORTED_ABIS = ("arm64-v8a", "x86_64")
DEFAULT_ABIS = ("arm64-v8a",)

VERSION = re.compile(r"(\d+)\.(\d+)\.(\d+)(?:-rc\.([1-9]\d*))?")
ENGINE_VERSION = re.compile(r'^#define[ \t]+ENGINE_VERSION[ \t]+"([^"\r\n]*)"', re.MULTILINE)
PACKAGE_NAME = re.compile(r"[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+")
# Android の debug 鍵の慣例(Android Studio が作るものと同じ値)。
DEBUG_KEY_ALIAS = "androiddebugkey"
DEBUG_KEY_PASSWORD = "android"
DEBUG_KEY_DNAME = "CN=Android Debug,O=Android,C=US"


class BuildError(Exception):
    pass


def engine_version(config_text: str) -> str:
    matches = ENGINE_VERSION.findall(config_text)
    if len(matches) != 1:
        raise BuildError(f"ENGINE_VERSION の定義が1つではありません: {len(matches)} 件")
    return matches[0]


def version_code(version: str) -> int:
    """rc は同じ版の正式版より小さくし、版の順に増やす(例: 2.0.0-rc.4 -> 2000004, 2.0.0 -> 2000099)。"""
    match = VERSION.fullmatch(version)
    if not match:
        raise BuildError(f"版の形式が違います: {version}")
    major, minor, patch, rc = match.groups()
    if int(minor) > 99 or int(patch) > 99 or (rc is not None and int(rc) > 98):
        raise BuildError(f"versionCode に収まらない版です: {version}")
    return int(major) * 1_000_000 + int(minor) * 10_000 + int(patch) * 100 + (int(rc) if rc else 99)


def parse_abis(text: str) -> list[str]:
    abis = [abi for abi in text.split(",") if abi]
    unknown = [abi for abi in abis if abi not in SUPPORTED_ABIS]
    if not abis or unknown:
        raise BuildError(f"ABI は {', '.join(SUPPORTED_ABIS)} から選んでください: {text}")
    return [abi for abi in SUPPORTED_ABIS if abi in abis]


def enginelist_xml(abis: list[str], version: str) -> str:
    # name に版を入れ、ShogiDroid2 の配る kh.apk(com.siganus.oexengine.kh)と一覧で区別できるようにする。
    # assets は OEXEngine の書式で必須の属性。KH は評価関数を持たないので、指す先は空でよい
    # (ShogiDroid2 の配布する kh.apk も同じ)。
    return (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        "<enginelist>\n"
        f"    <engine name={quoteattr(f'{ENGINE_NAME} {version}')} filename={quoteattr(LIBRARY_NAME)}"
        f' target={quoteattr("|".join(abis))} assets="engine_data"/>\n'
        "</enginelist>\n"
    )


def manifest_xml(template: str, package: str) -> str:
    if not PACKAGE_NAME.fullmatch(package):
        raise BuildError(f"package 名の形式が違います: {package}")
    if "@PACKAGE@" not in template:
        raise BuildError("AndroidManifest.xml に @PACKAGE@ がありません")
    return template.replace("@PACKAGE@", package)


def largest_png_in_ico(data: bytes) -> bytes:
    _, kind, count = struct.unpack_from("<HHH", data, 0)
    if kind != 1:
        raise BuildError("ICO ではありません")
    best = (0, b"")
    for index in range(count):
        width, _, _, _, _, _, size, offset = struct.unpack_from("<BBBBHHII", data, 6 + 16 * index)
        image = data[offset : offset + size]
        if image.startswith(b"\x89PNG\r\n\x1a\n") and (width or 256) > best[0]:
            best = (width or 256, image)
    if not best[1]:
        raise BuildError("ICO に PNG の層がありません")
    return best[1]


def run(command: list[str | Path], **kwargs) -> None:
    print("+", " ".join(str(part) for part in command), flush=True)
    subprocess.run([str(part) for part in command], check=True, **kwargs)


def find_ndk_build(ndk: Path | None) -> Path:
    candidates = []
    if ndk:
        candidates.append(ndk / "ndk-build")
    if os.environ.get("ANDROID_NDK_HOME"):
        candidates.append(Path(os.environ["ANDROID_NDK_HOME"]) / "ndk-build")
    if shutil.which("ndk-build"):
        candidates.append(Path(shutil.which("ndk-build")))
    candidates.append(Path.home() / "android/android-ndk-r30/ndk-build")
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise BuildError("ndk-build が見つかりません。--ndk で NDK の場所を指定してください")


def find_sdk(sdk: Path | None) -> Path:
    candidates = [sdk] if sdk else []
    candidates += [Path(os.environ[name]) for name in ("ANDROID_HOME", "ANDROID_SDK_ROOT") if os.environ.get(name)]
    candidates.append(Path.home() / "android/sdk")
    for candidate in candidates:
        if (candidate / "build-tools").is_dir() and (candidate / "platforms").is_dir():
            return candidate
    raise BuildError("Android SDK(build-tools と platforms)が見つかりません。--sdk で指定してください")


def find_build_tools(sdk: Path) -> Path:
    build_tools = sdk / "build-tools" / BUILD_TOOLS_VERSION
    if not build_tools.is_dir():
        raise BuildError(f"build-tools {BUILD_TOOLS_VERSION} がありません: {build_tools}")
    return build_tools


def find_android_jar(sdk: Path) -> Path:
    android_jar = sdk / f"platforms/android-{TARGET_SDK}/android.jar"
    if not android_jar.is_file():
        raise BuildError(f"platforms android-{TARGET_SDK} がありません: {android_jar}")
    return android_jar


def pgo_arguments(profile: Path | None) -> list[str]:
    if not profile:
        return []
    if not profile.is_file():
        raise BuildError(f"PGO の profile がありません: {profile}")
    flag = f"-fprofile-instr-use={profile.resolve()}"
    return [f"APP_CPPFLAGS={flag}", f"APP_LDFLAGS={flag}"]


def build_engine(ndk_build: Path, abis: list[str], work: Path, jobs: int, pgo: list[str]) -> dict[str, Path]:
    # 初代向けの android_build.sh と違い、中間物は repo 直下の obj/ と libs/ ではなく work に置く。
    libs = work / "libs"
    run(
        [
            ndk_build,
            f"-j{jobs}",
            "NDK_PROJECT_PATH=.",
            "APP_BUILD_SCRIPT=jni/Android.mk",
            "NDK_APPLICATION_MK=jni/Application.mk",
            f"NDK_OUT={work / 'obj'}",
            f"NDK_LIBS_OUT={libs}",
            f"APP_ABI={' '.join(abis)}",
            "YANEURAOU_EDITION=USER_ENGINE",
            *pgo,
        ],
        cwd=ROOT,
    )
    binaries = {abi: libs / abi / f"{ENGINE_NAME}_{abi}" for abi in abis}
    missing = [str(path) for path in binaries.values() if not path.is_file()]
    if missing:
        raise BuildError(f"ndk-build の出力がありません: {', '.join(missing)}")
    return binaries


def compile_dex(java: str, build_tools: Path, android_jar: Path, work: Path) -> Path:
    classes = work / "classes"
    dex = work / "dex"
    for directory in (classes, dex):
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir(parents=True)
    sources = sorted((PROJECT / "java").rglob("*.java"))
    # javac 本体の無い JRE でも jdk.compiler module があれば動くよう、module を直接呼ぶ。
    # JRE には --release が使う ct.sym が無いので、android.jar を bootclasspath に置く(Java 8 の書式)。
    run(
        [java, "-m", "jdk.compiler/com.sun.tools.javac.Main", "-source", "8", "-target", "8", "-Xlint:-options"]
        + ["-bootclasspath", android_jar, "-d", classes, *sources]
    )
    run(
        [build_tools / "d8", "--release", "--min-api", str(MIN_SDK), "--lib", android_jar, "--output", dex]
        + sorted(classes.rglob("*.class"))
    )
    return dex / "classes.dex"


def link_resources(
    build_tools: Path,
    android_jar: Path,
    work: Path,
    abis: list[str],
    package: str,
    version: str,
    with_brand: bool,
) -> Path:
    res = work / "res"
    shutil.rmtree(res, ignore_errors=True)
    shutil.copytree(PROJECT / "res", res)
    (res / "xml").mkdir()
    (res / "xml/enginelist.xml").write_text(enginelist_xml(abis, version), encoding="utf-8")
    if with_brand:
        (res / "mipmap-xxxhdpi").mkdir()
        (res / "mipmap-xxxhdpi/ic_launcher.png").write_bytes(largest_png_in_ico(ICON_PATH.read_bytes()))
    else:
        (res / "values/icon.xml").write_text(
            '<?xml version="1.0" encoding="utf-8"?>\n<resources>\n'
            '    <item name="ic_launcher" type="mipmap">@android:drawable/sym_def_app_icon</item>\n'
            "</resources>\n",
            encoding="utf-8",
        )
    manifest = work / "AndroidManifest.xml"
    manifest.write_text(manifest_xml((PROJECT / "AndroidManifest.xml").read_text(encoding="utf-8"), package))
    assets = work / "assets"
    shutil.rmtree(assets, ignore_errors=True)
    assets.mkdir()
    shutil.copy2(LICENSE_PATH, assets / "Copying.txt")

    compiled = work / "res.zip"
    run([build_tools / "aapt2", "compile", "--dir", res, "-o", compiled])
    linked = work / "linked.apk"
    run(
        [build_tools / "aapt2", "link", "-I", android_jar, "--manifest", manifest, "-A", assets, "-o", linked]
        + ["--min-sdk-version", str(MIN_SDK), "--target-sdk-version", str(TARGET_SDK)]
        + ["--version-code", str(version_code(version)), "--version-name", version, compiled]
    )
    return linked


def assemble(linked: Path, dex: Path, binaries: dict[str, Path], out_apk: Path, zipalign: Path) -> None:
    unaligned = out_apk.with_suffix(".unaligned.apk")
    shutil.copy2(linked, unaligned)
    with zipfile.ZipFile(unaligned, "a", compression=zipfile.ZIP_DEFLATED) as archive:
        archive.write(dex, "classes.dex")
        for abi, binary in binaries.items():
            archive.write(binary, f"lib/{abi}/{LIBRARY_NAME}")
    run([zipalign, "-P", "16", "-f", "4", unaligned, out_apk])
    unaligned.unlink()


def ensure_debug_keystore(keystore: Path) -> None:
    if keystore.exists():
        return
    keystore.parent.mkdir(parents=True, exist_ok=True)
    run(
        ["keytool", "-genkeypair", "-keystore", keystore, "-storepass", DEBUG_KEY_PASSWORD]
        + ["-alias", DEBUG_KEY_ALIAS, "-keypass", DEBUG_KEY_PASSWORD, "-keyalg", "RSA", "-keysize", "2048"]
        + ["-validity", "10000", "-dname", DEBUG_KEY_DNAME]
    )


def debug_sign(apksigner: Path, unsigned: Path, signed: Path, keystore: Path) -> None:
    ensure_debug_keystore(keystore)
    run(
        [apksigner, "sign", "--ks", keystore, "--ks-pass", f"pass:{DEBUG_KEY_PASSWORD}"]
        + ["--ks-key-alias", DEBUG_KEY_ALIAS, "--key-pass", f"pass:{DEBUG_KEY_PASSWORD}"]
        + ["--v4-signing-enabled", "false", "--out", signed, unsigned]
    )
    run([apksigner, "verify", "--verbose", signed])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--abi", default=",".join(DEFAULT_ABIS), help="入れる ABI(カンマ区切り)")
    parser.add_argument("--package", default=DEFAULT_PACKAGE, help="applicationId")
    parser.add_argument("--out", type=Path, default=ROOT / "build/shogidroid2")
    parser.add_argument("--ndk", type=Path, help="NDK の場所(ndk-build のあるディレクトリ)")
    parser.add_argument("--sdk", type=Path, help="Android SDK の場所")
    parser.add_argument("--java", default=shutil.which("java") or "java")
    parser.add_argument("--pgo-profile", type=Path, help="PGO に使う kh.profdata")
    parser.add_argument("--jobs", type=int, default=cap_jobs(os.cpu_count() or 1))
    parser.add_argument("--debug-sign", action="store_true", help="debug 鍵で署名した APK も作る")
    parser.add_argument("--debug-keystore", type=Path, default=Path.home() / ".android/debug.keystore")
    parser.add_argument("--with-brand", action="store_true", help="assets/brand のアイコンを launcher のアイコンにする")
    args = parser.parse_args(argv)

    try:
        abis = parse_abis(args.abi)
        version = engine_version(CONFIG_PATH.read_text(encoding="utf-8"))
        version_code(version)
        manifest_xml((PROJECT / "AndroidManifest.xml").read_text(encoding="utf-8"), args.package)
        ndk_build = find_ndk_build(args.ndk)
        sdk = find_sdk(args.sdk)
        build_tools = find_build_tools(sdk)
        android_jar = find_android_jar(sdk)
        pgo = pgo_arguments(args.pgo_profile)

        out = args.out.resolve()
        out.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="work-", dir=out) as temp:
            work = Path(temp)
            binaries = build_engine(ndk_build, abis, work, args.jobs, pgo)
            dex = compile_dex(args.java, build_tools, android_jar, work)
            linked = link_resources(build_tools, android_jar, work, abis, args.package, version, args.with_brand)
            unsigned = out / f"KomoringHeights-{version}-shogidroid2-unsigned.apk"
            assemble(linked, dex, binaries, unsigned, build_tools / "zipalign")
        print(f"unsigned: {unsigned} ({unsigned.stat().st_size} bytes, {','.join(abis)}, {args.package})")
        if args.debug_sign:
            signed = out / f"KomoringHeights-{version}-shogidroid2-debug.apk"
            debug_sign(build_tools / "apksigner", unsigned, signed, args.debug_keystore)
            print(f"debug: {signed} ({signed.stat().st_size} bytes)")
    except (BuildError, subprocess.CalledProcessError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
