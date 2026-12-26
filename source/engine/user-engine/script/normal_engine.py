"""Pythonテストが使う通常build（source/kh-usi-engine）の有無と鮮度を確認する。

binaryが無い・ソースより古いときにテストをskipすると、検証が黙って抜ける。
古いbinaryのまま実行すると、現在のソースとは無関係な偽の失敗が出る。
そのため既定では「build し直す」エラーにする。意図して省くときだけ
KH_ALLOW_NO_ENGINE=1 を指定し、その場合はskipの理由が runner の要約に出る。
KH_USI_ENGINE で別binaryを明示したときは、そのbinaryの有無だけを確認する。
"""

import os
import subprocess
from pathlib import Path

from job_limit import cap_jobs

REPO_ROOT = Path(__file__).resolve().parents[4]
ALLOW_ENV = "KH_ALLOW_NO_ENGINE"
BUILD_SUFFIXES = {".cpp", ".cc", ".c", ".h", ".hpp"}
# normal build が読むMakefile。user-engine/Makefile はテスト用で、`make normal` の入力ではない。
BUILD_MAKEFILES = {"source/Makefile"}
# engine のbuildに関わらないディレクトリ（user-engine のテストと補助ファイル）。
IGNORED_PREFIXES = (
    "source/engine/user-engine/tests/",
    "source/engine/user-engine/script/",
    "source/engine/user-engine/docs/",
    "source/engine/user-engine/wasm/",
)


def engine_path(repo: Path = REPO_ROOT) -> Path:
    return Path(os.environ.get("KH_USI_ENGINE", repo / "source" / "kh-usi-engine"))


def allow_missing() -> bool:
    return os.environ.get(ALLOW_ENV) == "1"


def build_inputs(repo: Path = REPO_ROOT) -> list[str]:
    """build入力になりうるファイル（git管理下のソースと source/Makefile）の相対パス。"""
    listed = subprocess.run(
        ["git", "-C", str(repo), "ls-files", "-z", "--", "source"],
        capture_output=True,
        check=True,
    ).stdout.decode()
    return [
        name
        for name in listed.split("\0")
        if name
        and not name.startswith(IGNORED_PREFIXES)
        and (name in BUILD_MAKEFILES or Path(name).suffix in BUILD_SUFFIXES)
    ]


def engine_dependencies(repo: Path, names: list[str]) -> set[str] | None:
    """前回の通常buildが読んだファイル（obj の .d の依存）を source/ 始まりの相対パスで返す。

    分からないとき（main.d が無い）は None。
    """
    if not (repo / "obj/main.d").is_file():
        return None
    dependencies = set()
    for name in names:
        source = Path(name)
        if source.suffix != ".cpp":
            continue
        # .d は names の翻訳単位の分だけ読む。obj/pgo などの別buildの .d を混ぜない。
        depfile = repo / "obj" / source.relative_to("source").with_suffix(".d")
        if not depfile.is_file():
            continue
        # 先頭の論理行が「object: 依存...」で、以降は -MP の空ルール。パスは source/ からの相対。
        rule = depfile.read_text().replace("\\\n", " ").split("\n", 1)[0]
        dependencies.update(os.path.normpath(f"source/{path}") for path in rule.partition(":")[2].split())
    return dependencies


def newest_of(repo: Path, names: list[str]) -> tuple[float, str] | None:
    newest = None
    for name in names:
        try:
            mtime = (repo / name).stat().st_mtime
        except FileNotFoundError:
            continue  # 削除済みでまだ未commitのファイル
        if newest is None or mtime > newest[0]:
            newest = (mtime, name)
    return newest


def newest_build_input(repo: Path = REPO_ROOT) -> tuple[float, str] | None:
    """build_inputs() のうち最も新しい更新時刻と相対パス。"""
    return newest_of(repo, build_inputs(repo))


def newest_engine_input(repo: Path = REPO_ROOT) -> tuple[float, str] | None:
    """通常engineのbuild入力のうち最も新しい更新時刻と相対パス。

    通常buildが読まないファイルは、新しくても `make normal` がengineを作り直さないので除く。
    """
    names = build_inputs(repo)
    dependencies = engine_dependencies(repo, names)
    if dependencies is not None:
        names = [name for name in names if name in BUILD_MAKEFILES or name in dependencies]
    return newest_of(repo, names)


def problem(repo: Path = REPO_ROOT) -> str | None:
    """binaryを使えない理由を返す。使えるときは None。"""
    engine = engine_path(repo)
    if not engine.is_file():
        return f"通常engineがない: {engine}。`cd source && make -j$(nproc) normal` で build する"
    if "KH_USI_ENGINE" in os.environ:
        return None
    newest = newest_engine_input(repo)
    if newest is not None and newest[0] > engine.stat().st_mtime:
        return f"通常engineがソースより古い（{newest[1]} が新しい）: {engine}。`cd source && make -j$(nproc) normal` で build し直す"
    return None


def ensure_built(repo: Path = REPO_ROOT) -> str | None:
    """通常engineが無い・古いときは `make normal` で build し直してから、problem() と同じ判定を返す。

    KH_USI_ENGINE（外部engine指定）と KH_ALLOW_NO_ENGINE=1（意図して省く）のときは build せず、problem() の結果をそのまま返す。
    engine が新しいときは build しない。
    """
    reason = problem(repo)
    if reason is None or "KH_USI_ENGINE" in os.environ or allow_missing():
        return reason
    print(f"通常engineを build する（{reason}）", flush=True)
    proc = build_normal(repo)
    if proc.returncode != 0:
        tail = "\n".join(proc.stderr.splitlines()[-40:] or proc.stdout.splitlines()[-40:])
        return f"通常engineの build に失敗した（make normal）:\n{tail}"
    return problem(repo)


def build_normal(repo: Path = REPO_ROOT) -> subprocess.CompletedProcess:
    """`cd source && make -j$(nproc) normal` と同じ build を行う。"""
    return subprocess.run(
        ["make", f"-j{cap_jobs(os.cpu_count() or 1)}", "normal"],
        cwd=repo / "source",
        capture_output=True,
        text=True,
        check=False,
    )
