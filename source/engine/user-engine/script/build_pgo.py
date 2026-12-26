#!/usr/bin/env python3
"""PGO（profile-guided optimization）版 kh-usi-engine を作る（`make pgo` の本体）。

既定は 2 段 build:

1. `make normal PGO=generate` で obj/pgo/gen/ に計測版を build する
2. 代表局面を Threads=1 で実行して profraw を出す
3. `llvm-profdata merge` で obj/pgo/profile/kh.profdata に結合する
4. `make normal PGO=use PGO_PROFILE=...` で obj/pgo/use/ に build し直し、source/kh-usi-engine-pgo（Windows は .exe）を作る
5. build_artifact_manifest.py で pgo 版の stamp を書く

`--profdata` を渡すと 2〜3 を省いて既存の profile で 4 だけを行う（実行できない target や、他 variant で
取った profile の流用に使う）。`--train-only` は 1〜3 だけで止める。

通常版（obj/、source/kh-usi-engine）には触れない。PGO の flag は source/Makefile の PGO ブロックが持つ。
clang 専用（gcc の profile 形式は別）。profile 局面は評価用の局面（measure_pgo_nps.py）と重ねない。
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

from job_limit import cap_jobs

REPO_ROOT = Path(__file__).resolve().parents[4]
PGO_ROOT = REPO_ROOT / "obj" / "pgo"
PGO_ENGINE = (
    REPO_ROOT
    / "source"
    / ("kh-usi-engine-pgo.exe" if sys.platform in ("win32", "cygwin", "msys") else "kh-usi-engine-pgo")
)

# profile 用の代表局面（USI の sfen）。nps の評価局面（measure_pgo_nps.py の CASES）とは重ねない。
TRAINING_SFENS = (
    "p3l3+P/1s1l2p2/5+P3/gp3NPpp/+R1S2+bLg1/1+pkN3G1/3p1P3/2N1S2R1/N4+p2B b S3Pgl3p 1",
    "g3p3+r/3lPG3/1s4ppp/1l1B4P/L2b1kPl1/3+p3+R+p/3+p2+s1S/+NP+p1gS3/1g+p2P3 b 4P3n 1",
    "1pg2p1l1/3gG1n2/6S2/1Sbp5/2p2s2L/1l2P1+p2/LR4+R2/k6P1/2+p+s1G1+p1 b B6P3n3p 1",
    "1+P+b1+P3+L/3s3b1/p1gPpp3/N3g1lP1/2+r1S1k1P/9/2+p1+R2p1/9/9 b 2SN3P2g2n2l5p 1",
    "2+r1l2lk/4p1+bp1/9/9/1ln1+p1n2/p2s1s1ng/9/4s4/2+p4+p1 b RBGSNP2gl11p 1",
)


def make_engine(make_args: list[str], objdir: Path, target: Path, pgo_args: list[str], jobs: int) -> None:
    source = REPO_ROOT / "source"
    command = [
        "make",
        f"-j{jobs}",
        *make_args,
        f"OBJDIR={os.path.relpath(objdir, source)}",
        f"TARGET={os.path.relpath(target, source)}",
        *pgo_args,
        "normal",
    ]
    subprocess.run(command, cwd=source, check=True)


def run_training(engine: Path, profile_dir: Path, nodes: int, hash_mb: int) -> None:
    """各局面で engine を 1 プロセス起動し、NodesLimit まで探索させて profraw を書かせる。"""
    for index, sfen in enumerate(TRAINING_SFENS):
        env = dict(os.environ, LLVM_PROFILE_FILE=str(profile_dir / f"train-{index}-%p.profraw"))
        script = "\n".join(
            [
                "usi",
                "setoption name Threads value 1",
                f"setoption name USI_Hash value {hash_mb}",
                f"setoption name NodesLimit value {nodes}",
                "isready",
                f"position sfen {sfen}",
                "go",
            ]
        )
        # go の終了（bestmove）を待ってから quit する。stdin を閉じるだけでは終了しない場合に備える。
        process = subprocess.Popen(
            [str(engine)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
            env=env,
        )
        assert process.stdin is not None and process.stdout is not None
        process.stdin.write(script + "\n")
        process.stdin.flush()
        for line in process.stdout:
            if line.startswith(("bestmove", "checkmate")):
                break
        process.stdin.write("quit\n")
        process.stdin.flush()
        process.stdin.close()
        process.stdout.read()
        if process.wait() != 0:
            raise RuntimeError(f"profile 取得用の実行が失敗した: index={index}")


PROFDATA_STAMP = ".profdata.sha256"


def prepare_use_dir(use_dir: Path, profdata: Path) -> None:
    """use_dir の obj が今回の profdata で作られたものでなければ消す。

    profile が違う obj を混ぜると LTO link が ProfileSummary の不一致で失敗する。
    同じ profdata なら obj を再利用する。stamp が無い（旧版で作った）use_dir も消す。
    """
    digest = hashlib.sha256(profdata.read_bytes()).hexdigest()
    stamp = use_dir / PROFDATA_STAMP
    if not stamp.is_file() or stamp.read_text().strip() != digest:
        shutil.rmtree(use_dir, ignore_errors=True)
        use_dir.mkdir(parents=True)
        stamp.write_text(digest + "\n")


def find_profdata(make_args: list[str]) -> str:
    """compiler と版が合う llvm-profdata を返す（古い版は新しい版の profraw を読めない）。

    優先順: 環境変数 LLVM_PROFDATA、COMPILER=clang++-19 に対する llvm-profdata-19、macOS の `xcrun --find`、PATH。
    """
    explicit = os.environ.get("LLVM_PROFDATA")
    if explicit:
        return explicit
    compiler = next((arg.split("=", 1)[1] for arg in make_args if arg.startswith("COMPILER=")), "")
    version = re.search(r"-(\d+)$", compiler)
    if version and shutil.which(f"llvm-profdata-{version.group(1)}"):
        return f"llvm-profdata-{version.group(1)}"
    if sys.platform == "darwin":
        found = subprocess.run(["xcrun", "--find", "llvm-profdata"], capture_output=True, text=True, check=False)
        if found.returncode == 0 and found.stdout.strip():
            return found.stdout.strip()
    found_path = shutil.which("llvm-profdata")
    if not found_path:
        raise RuntimeError("llvm-profdata が見つからない。LLVM_PROFDATA で指定する")
    return found_path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--jobs", type=int, default=cap_jobs(os.cpu_count() or 1))
    parser.add_argument("--nodes", type=int, default=2_000_000, help="局面ごとの NodesLimit (default: 2000000)")
    parser.add_argument("--hash", type=int, default=256, help="profile 取得時の USI_Hash [MB] (default: 256)")
    parser.add_argument("--root", type=Path, default=PGO_ROOT, help="作業ディレクトリ (default: obj/pgo)")
    parser.add_argument("--profdata", type=Path, help="既存の profdata を使い、計測版の build と実行を省く")
    parser.add_argument("--train-only", action="store_true", help="profdata を作るところで止める")
    parser.add_argument(
        "make_args", nargs="*", help="source/Makefile へそのまま渡す引数（例: TARGET_CPU=AVX2 COMPILER=clang++）"
    )
    args = parser.parse_args()
    if args.profdata and args.train_only:
        parser.error("--profdata と --train-only は同時に指定できない")

    make_args = args.make_args or ["TARGET_CPU=AVX2", "COMPILER=clang++"]
    root = args.root.resolve()
    gen_dir = root / "gen"
    use_dir = root / "use"
    profile_dir = root / "profile"
    gen_engine = gen_dir / "kh-usi-engine"
    pgo_engine = PGO_ENGINE if root == PGO_ROOT else root / "kh-usi-engine"
    profdata = args.profdata.resolve() if args.profdata else profile_dir / "kh.profdata"

    (root / ".build-success").unlink(missing_ok=True)
    if not args.profdata:
        shutil.rmtree(profile_dir, ignore_errors=True)
        profile_dir.mkdir(parents=True)
        make_engine(make_args, gen_dir, gen_engine, ["PGO=generate"], args.jobs)
        run_training(gen_engine, profile_dir, args.nodes, args.hash)
        raw_files = sorted(profile_dir.glob("*.profraw"))
        if not raw_files:
            raise RuntimeError("profraw が出力されなかった")
        subprocess.run([find_profdata(make_args), "merge", "-output", str(profdata), *map(str, raw_files)], check=True)
        # 大きい中間生成物は残さない。
        for raw in raw_files:
            raw.unlink()
        shutil.rmtree(gen_dir, ignore_errors=True)
        print(f"profdata: {profdata}")
        if args.train_only:
            return 0
    elif not profdata.is_file():
        raise RuntimeError(f"profdata が見つからない: {profdata}")

    # use 側の古い binary を消して必ず再リンクさせる（obj は同じ profdata のときだけ再利用する）。
    prepare_use_dir(use_dir, profdata)
    pgo_engine.unlink(missing_ok=True)
    make_engine(make_args, use_dir, pgo_engine, ["PGO=use", f"PGO_PROFILE={profdata}"], args.jobs)

    if root == PGO_ROOT:
        subprocess.run(
            [sys.executable, str(Path(__file__).with_name("build_artifact_manifest.py")), "--kind", "pgo", "--write"],
            cwd=REPO_ROOT,
            check=True,
        )
    print(f"PGO 版 engine: {pgo_engine}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
