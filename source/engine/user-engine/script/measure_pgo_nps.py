#!/usr/bin/env python3
"""複数の USI engine（通常版と PGO 版など）の nps を、同じ局面で交互に測って中央値を比べる。

nps は「探索 node 数 ÷ go から bestmove までの wall 時間」で求める。
Threads=1・NodesLimit 固定で、先頭の engine（base）と残りの engine（candidate）を交互に `--rounds` 回ずつ実行し、
各 candidate の base に対する比と、局面をまたいだ幾何平均を出す。
局面は build_pgo.py の profile 局面と重ならない代表局面（nps の評価専用）。
"""

from __future__ import annotations

import argparse
import os
import re
import statistics
import subprocess
import sys
import time

CASES = {
    "zukou-0": "1pG1B4/Gs+P6/pP7/n1ls5/3k5/nL4+r1b/1+p1p+R4/1S7/2N6 b SP2gn2l11p 1",
    "hf-504e6c3e": "9/9/6+R2/9/9/7gk/9/8+B/8L b Lrb3g4s4n2l18p 1",
    "mate11-1": "l3+Rpknl/9/4G1pg1/pP+B2Ssp1/1npnP4/4KP2P/P2P4L/2GS4G/LR7 b SN6Pbp 151",
}


def is_too_short(walls: list[float], min_seconds: float) -> bool:
    """wall 時間の中央値が min_seconds 未満なら、起動・終了の固定費が支配して nps が過小に出るので True。"""
    return statistics.median(walls) < min_seconds


def run_once(engine: str, sfen: str, nodes_limit: int, hash_mb: int, cpu: int | None) -> tuple[float, int, str, float]:
    """(nps, 探索 node 数, 最終 info の score と PV 先頭, wall 時間 [s]) を返す。

    詰みを証明して終わった探索（最終 info が score mate）は最終 info の nodes を、そうでなければ
    NodesLimit に達して終わったとみなして nodes_limit を使う（NodesLimit 終了時には最終 info が出ない）。
    """
    process = subprocess.Popen(
        [engine],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        text=True,
        bufsize=1,
        preexec_fn=(lambda: os.sched_setaffinity(0, {cpu})) if cpu is not None else None,
    )
    assert process.stdin is not None and process.stdout is not None

    def send(command: str) -> None:
        process.stdin.write(command + "\n")
        process.stdin.flush()

    def wait_for(prefix: str) -> None:
        for line in process.stdout:
            if line.strip() == prefix:
                return

    send("usi")
    wait_for("usiok")
    for name, value in (
        ("Threads", "1"),
        ("USI_Hash", str(hash_mb)),
        ("PvInterval", "1000"),
        ("NodesLimit", str(nodes_limit)),
    ):
        send(f"setoption name {name} value {value}")
    send("isready")
    wait_for("readyok")
    send(f"position sfen {sfen}")
    start = time.monotonic()
    send("go")
    last = ""
    last_pv = ""
    for line in process.stdout:
        if line.startswith("info") and " nodes " in line:
            last = line
            if " pv " in line:
                last_pv = line
        if line.startswith(("bestmove", "checkmate")):
            break
    wall = time.monotonic() - start
    send("quit")
    process.wait()
    nodes = int(re.search(r" nodes (\d+)", last).group(1))
    score = re.search(r"score (\S+ \S+)", last)
    if not (score and score.group(1).startswith("mate")):
        nodes = nodes_limit
    # 最終 info は `string ...` で PV を持たないことがあり、その行を split すると時間依存の nps・time が混ざる。
    pv = last_pv.split(" pv ")[-1].split()[:6] if last_pv else []
    return nodes / wall, nodes, f"{score.group(1) if score else '?'} {' '.join(pv)}", wall


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("engines", nargs="+", help="先頭が比較元（通常版）、残りが比較先（PGO 版など）の engine")
    parser.add_argument("--rounds", type=int, default=7)
    parser.add_argument("--nodes", type=int, default=4_000_000, help="NodesLimit (default: 4000000)")
    parser.add_argument(
        "--min-seconds",
        type=float,
        default=0.5,
        help="wall 時間の中央値がこれ未満の局面は警告を出し、幾何平均から外す (default: 0.5)",
    )
    parser.add_argument("--cpu", type=int, help="engine を固定する CPU 番号（省略時は固定しない）")
    parser.add_argument("--hash", type=int, default=1024, help="USI_Hash [MB] (default: 1024)")
    args = parser.parse_args()

    if len(args.engines) < 2:
        parser.error("engine は 2 つ以上必要")
    engines = {"base": args.engines[0], **{f"cand{i}": e for i, e in enumerate(args.engines[1:], 1)}}
    ratios: dict[str, list[float]] = {name: [] for name in engines if name != "base"}
    for case, sfen in CASES.items():
        runs: dict[str, list[tuple[float, int, str, float]]] = {name: [] for name in engines}
        for _ in range(args.rounds):
            for name, engine in engines.items():
                runs[name].append(run_once(engine, sfen, args.nodes, args.hash, args.cpu))
        medians = {name: statistics.median(r[0] for r in rs) for name, rs in runs.items()}
        same = len({(r[1], r[2]) for rs in runs.values() for r in rs}) == 1
        for name, rs in runs.items():
            print(f"{case} {name} median_nps={medians[name]:.0f} all={[round(r[0]) for r in rs]} nodes={rs[0][1]}")
        case_ratios = {name: medians[name] / medians["base"] for name in ratios}
        too_short = any(is_too_short([r[3] for r in rs], args.min_seconds) for rs in runs.values())
        if too_short:
            print(f"WARNING: {case} は wall 時間が {args.min_seconds}s 未満で nps が信頼できないため幾何平均から外す")
        else:
            for name, ratio in case_ratios.items():
                ratios[name].append(ratio)
        print(f"{case} ratios={ {n: round(r, 4) for n, r in case_ratios.items()} } identical_nodes_score_pv={same}")
    for name, rs in ratios.items():
        if not rs:
            print(f"{name} ({engines[name]}) geomean_ratio=n/a (全局面が短すぎる)")
            continue
        print(f"{name} ({engines[name]}) geomean_ratio={statistics.geometric_mean(rs):.4f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
