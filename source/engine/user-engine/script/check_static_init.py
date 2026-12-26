#!/usr/bin/env python3
"""`srcs/` の翻訳単位に動的グローバルコンストラクタ（SIOF の温床）が無いことを検査する。

翻訳単位間の静的初期化順（Static Initialization Order Fiasco）を防ぐため、
`obj/engine/user-engine/srcs/` 配下のオブジェクトファイルに動的コンストラクタ
（`_GLOBAL__sub_I_*`、`__cxx_global_var_init*`、`.init_array`、`.ctors`、`@llvm.global_ctors`）
が含まれていないことを確かめる。
"""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[4]
DEFAULT_OBJ_DIR = REPO_ROOT / "obj" / "engine" / "user-engine" / "srcs"

LLVM_BITCODE_MAGICS = (b"BC\xc0\xde", b"\xde\xc0\x17\x0b")
ELF_MAGIC = b"\x7fELF"
MACHO_MAGICS = (
    b"\xfe\xed\xfa\xce",
    b"\xce\xfa\xed\xfe",
    b"\xfe\xed\xfa\xcf",
    b"\xcf\xfa\xed\xfe",
    b"\xca\xfe\xba\xbe",
)

CTOR_SYMBOL_RE = re.compile(r"(?:^|\s)_?(?:_GLOBAL__sub_I_|__cxx_global_var_init)[^\s]*")
ELF_INIT_SECTION_RE = re.compile(
    r"^\s*\[\s*\d+\]\s+(\.(?:init_array|ctors)(?:\.[^\s]*)?)\s+\S+\s+[0-9a-fA-F]+\s+[0-9a-fA-F]+\s+([0-9a-fA-F]+)\b"
)


def classify_object(path: Path) -> str:
    head = path.read_bytes()[:4]
    if head in LLVM_BITCODE_MAGICS:
        return "bitcode"
    if head == ELF_MAGIC:
        return "elf"
    if head in MACHO_MAGICS:
        return "macho"
    return "unknown"


def _find_tool(*candidates: str) -> str | None:
    for name in candidates:
        found = shutil.which(name)
        if found:
            return found
    return None


def _check_symbols_with_nm(tool: str, paths: list[Path]) -> list[str]:
    if not paths:
        return []
    proc = subprocess.run(
        [tool, "-A", *(str(p) for p in paths)],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"{tool} failed ({proc.returncode}): {proc.stderr.strip()}")
    problems: list[str] = []
    for line in proc.stdout.splitlines():
        m = CTOR_SYMBOL_RE.search(line)
        if m:
            obj_path = line.split(":", 1)[0]
            problems.append(f"{obj_path}: global constructor symbol {m.group(0).strip()}")
    return problems


def _check_bitcode_global_ctors(paths: list[Path]) -> list[str]:
    """`__attribute__((constructor))` 等で `_GLOBAL__sub_I_` を持たない `@llvm.global_ctors` も検出する。"""
    # LLVM bitcode の STRTAB にはシンボル名がそのまま入るため、該当文字列がある .o だけ llvm-dis で確認する。
    candidates = [path for path in paths if b"llvm.global_ctors" in path.read_bytes()]
    if not candidates:
        return []
    llvm_dis = _find_tool("llvm-dis")
    if not llvm_dis:
        return [f"{path}: llvm.global_ctors found in bitcode (llvm-dis unavailable)" for path in candidates]
    problems: list[str] = []
    for path in candidates:
        proc = subprocess.run(
            [llvm_dis, str(path), "-o", "-"],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"{llvm_dis} failed for {path} ({proc.returncode}): {proc.stderr.strip()}")
        for line in proc.stdout.splitlines():
            if line.startswith("@llvm.global_ctors"):
                problems.append(f"{path}: @llvm.global_ctors present ({line.strip()[:120]})")
                break
    return problems


def _check_elf_init_sections(paths: list[Path]) -> list[str]:
    readelf = _find_tool("readelf", "llvm-readelf")
    if not readelf or not paths:
        return []
    problems: list[str] = []
    for path in paths:
        proc = subprocess.run(
            [readelf, "-S", "-W", str(path)],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"{readelf} failed for {path} ({proc.returncode}): {proc.stderr.strip()}")
        for line in proc.stdout.splitlines():
            m = ELF_INIT_SECTION_RE.match(line)
            if m and int(m.group(2), 16) > 0:
                problems.append(f"{path}: non-empty {m.group(1)} section (size=0x{m.group(2)})")
    return problems


def check_objects(paths: list[Path]) -> list[str]:
    """指定した `.o` ファイル群に動的グローバルコンストラクタが無いか検査し、違反一覧を返す。"""
    bitcode: list[Path] = []
    elf: list[Path] = []
    macho: list[Path] = []
    problems: list[str] = []

    for path in sorted(paths):
        kind = classify_object(path)
        if kind == "bitcode":
            bitcode.append(path)
        elif kind == "elf":
            elf.append(path)
        elif kind == "macho":
            macho.append(path)
        else:
            problems.append(f"{path}: unknown object format")

    if bitcode:
        llvm_nm = _find_tool("llvm-nm")
        if llvm_nm:
            problems.extend(_check_symbols_with_nm(llvm_nm, bitcode))
        problems.extend(_check_bitcode_global_ctors(bitcode))
        if not llvm_nm and not _find_tool("llvm-dis"):
            raise RuntimeError("llvm-nm / llvm-dis not found to inspect LLVM bitcode objects")

    if elf:
        nm = _find_tool("nm", "llvm-nm")
        if nm:
            problems.extend(_check_symbols_with_nm(nm, elf))
        problems.extend(_check_elf_init_sections(elf))
        if not nm and not _find_tool("readelf", "llvm-readelf"):
            raise RuntimeError("nm / readelf not found to inspect ELF objects")

    if macho:
        nm = _find_tool("nm", "llvm-nm")
        if not nm:
            raise RuntimeError("nm / llvm-nm not found to inspect Mach-O objects")
        problems.extend(_check_symbols_with_nm(nm, macho))

    return sorted(set(problems))


def check_dir(obj_dir: Path) -> list[str]:
    if not obj_dir.is_dir():
        return [f"object directory not found: {obj_dir}"]
    objects = sorted(obj_dir.rglob("*.o"))
    if not objects:
        return [f"no object files found under: {obj_dir}"]
    return check_objects(objects)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="user-engine の .o に動的グローバルコンストラクタが無いことを検査する。"
    )
    parser.add_argument(
        "--obj-dir",
        type=Path,
        default=DEFAULT_OBJ_DIR,
        help=f"検査対象の .o ディレクトリ（既定: {DEFAULT_OBJ_DIR}）",
    )
    args = parser.parse_args(argv)
    problems = check_dir(args.obj_dir)
    if problems:
        for problem in problems:
            print(problem, file=sys.stderr)
        print(
            "静的初期化順の不具合（SIOF）を防ぐため、srcs/ 配下の翻訳単位には動的グローバルコンストラクタを置かず、"
            "関数内 static または constexpr を使うこと。",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
