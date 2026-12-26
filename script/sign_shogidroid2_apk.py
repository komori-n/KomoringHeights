#!/usr/bin/env python3
"""CI が作った ShogiDroid2 向けの未署名 APK を、手元の release 用の鍵で署名して確かめる。

  python3 script/sign_shogidroid2_apk.py --tag kh-v2.0.0 --keystore <keystore> --alias <alias> \\
      [--out build/shogidroid2] <未署名の APK>

出力は配布名の `KomoringHeights-<版>-shogidroid2.apk`。パスワードは apksigner が端末で尋ねる
(端末が無ければ標準入力の1行を読む)。引数や環境変数では受け取らない。
APK の版が tag と合わないときと debug 鍵のときは、出力を作らずに失敗する。
手順は source/engine/user-engine/docs/dev/distribution/shogidroid2.md にある。
"""

from __future__ import annotations

import argparse
import hashlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from build_shogidroid2_apk import (
    DEFAULT_ABIS,
    DEFAULT_PACKAGE,
    ROOT,
    BuildError,
    find_build_tools,
    find_sdk,
    run,
    version_code,
)
from package_release import PackageError, version_of

PACKAGE_LINE = re.compile(r"^package: name='([^']*)' versionCode='([^']*)' versionName='([^']*)'", re.MULTILINE)
NATIVE_CODE_LINE = re.compile(r"^native-code: (.*)$", re.MULTILINE)
SIGNER_DN = re.compile(r"^Signer #1 certificate DN: (.*)$", re.MULTILINE)
SIGNER_SHA256 = re.compile(r"^Signer #1 certificate SHA-256 digest: ([0-9a-f]{64})$", re.MULTILINE)
DEBUG_COMMON_NAME = re.compile(r"\bCN\s*=\s*Android Debug\b", re.IGNORECASE)


def check_badging(badging: str, version: str) -> None:
    package = PACKAGE_LINE.search(badging)
    if not package:
        raise BuildError("APK の package の情報を読めません")
    name, code, version_name = package.groups()
    for label, actual, wanted in (
        ("package 名", name, DEFAULT_PACKAGE),
        ("版", version_name, version),
        ("versionCode", code, str(version_code(version))),
    ):
        if actual != wanted:
            raise BuildError(f"APK の {label} が違います: {actual}(期待: {wanted})")
    native_code = NATIVE_CODE_LINE.search(badging)
    abis = re.findall(r"'([^']+)'", native_code.group(1)) if native_code else []
    if abis != list(DEFAULT_ABIS):
        raise BuildError(f"APK の ABI が配布の対象と違います: {abis}")
    if re.search(r"^application-debuggable", badging, re.MULTILINE):
        raise BuildError("debuggable な APK は配れません")


def certificate_sha256(verification: str) -> str:
    if "Number of signers: 1\n" not in verification:
        raise BuildError("署名者が1つではありません")
    name = SIGNER_DN.search(verification)
    digest = SIGNER_SHA256.search(verification)
    if not name or not digest:
        raise BuildError("署名の証明書を読めません")
    if DEBUG_COMMON_NAME.search(name.group(1)):
        raise BuildError(f"debug 鍵の APK は配れません: {name.group(1)}")
    # 控えた値と見比べられるよう、keytool -list -v と同じ表記にする。
    return bytes.fromhex(digest.group(1)).hex(":").upper()


def capture(command: list[str | Path]) -> str:
    return subprocess.run([str(part) for part in command], check=True, text=True, stdout=subprocess.PIPE).stdout


def sign(unsigned: Path, version: str, keystore: Path, alias: str, out: Path, build_tools: Path) -> tuple[Path, str]:
    for path in (unsigned, keystore):
        if not path.is_file():
            raise BuildError(f"ファイルがありません: {path}")
    check_badging(capture([build_tools / "aapt2", "dump", "badging", unsigned]), version)

    out.mkdir(parents=True, exist_ok=True)
    target = out / f"KomoringHeights-{version}-shogidroid2.apk"
    with tempfile.TemporaryDirectory(prefix="sign-", dir=out) as temp:
        signed = Path(temp) / target.name
        # v4 の署名(.idsig)は adb の incremental install 用なので作らない。
        run(
            [build_tools / "apksigner", "sign", "--ks", keystore, "--ks-key-alias", alias]
            + ["--v4-signing-enabled", "false", "--out", signed, unsigned]
        )
        digest = certificate_sha256(capture([build_tools / "apksigner", "verify", "--verbose", "--print-certs", signed]))
        capture([build_tools / "zipalign", "-c", "-P", "16", "4", signed])
        signed.replace(target)
    return target, digest


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("unsigned", type=Path, help="CI の artifact に入っている未署名の APK")
    parser.add_argument("--tag", required=True, help="配布する tag(kh-v<版>)")
    parser.add_argument("--keystore", required=True, type=Path)
    parser.add_argument("--alias", required=True, help="keystore の中の鍵の名前")
    parser.add_argument("--out", type=Path, default=ROOT / "build/shogidroid2")
    parser.add_argument("--sdk", type=Path, help="Android SDK の場所")
    args = parser.parse_args(argv)
    try:
        build_tools = find_build_tools(find_sdk(args.sdk))
        version = version_of(args.tag)
        target, digest = sign(args.unsigned, version, args.keystore, args.alias, args.out, build_tools)
    except (BuildError, PackageError, subprocess.CalledProcessError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(f"signed: {target} ({target.stat().st_size} bytes)")
    print(f"APK の SHA-256: {hashlib.sha256(target.read_bytes()).hexdigest()}")
    print(f"鍵の証明書の SHA-256: {digest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
