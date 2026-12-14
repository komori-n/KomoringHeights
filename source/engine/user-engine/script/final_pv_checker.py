"""pv_mate1_scan で最終 PV と探索前の手順を、保存 TT とは独立に検査する。"""

import re
import subprocess
from pathlib import Path

DEFAULT_FINAL_PV_CHECKER = Path(__file__).resolve().parent.parent / "out" / "pv_mate1_scan"


def verify_final_pv(checker, sfen, moves, root_and_if_checked=False, history=None, report_unused=False):
    """最終checkmateの合法性と終端を保存TTとは独立に検査する。"""
    if not moves or not all(re.fullmatch(r"(?:[1-9][a-i][1-9][a-i]\+?|[PLNSGBR]\*[1-9][a-i])", move) for move in moves):
        return {"pass": False, "reason": "invalid_final_pv", "detail": "invalid USI move"}
    command = [str(checker), "--verify-pv", "--certified-terminal", "--sfen", sfen, "--moves", " ".join(moves)]
    if report_unused:
        command.append("--report-unused")
    if history is not None:
        command.extend(["--history", " ".join(history)])
    if root_and_if_checked:
        command.append("--root-and-if-checked")
    try:
        proc = subprocess.run(command, capture_output=True, text=True, timeout=30, check=False)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return {"pass": False, "reason": "checker_unavailable", "detail": str(exc)}
    lines = proc.stdout.strip().splitlines()
    if proc.returncode == 0 and lines:
        terminal = {
            "valid strict mate": "strict",
            "valid certified capture mate immediate": "immediate",
            "valid certified capture mate descending_long_effect": "descending_long_effect",
            "valid certified capture mate actual_capture_tree": "actual_capture_tree",
        }.get(lines[0])
        if terminal is not None:
            if report_unused:
                match = re.fullmatch(r"unused (\d+)", lines[1]) if len(lines) == 2 else None
                if not match:
                    return {"pass": False, "reason": "checker_failed", "detail": "missing unused count"}
                return {"pass": True, "reason": None, "terminal": terminal, "unused": int(match.group(1))}
            if len(lines) == 1:
                return {"pass": True, "reason": None, "terminal": terminal}
    return {
        "pass": False,
        "reason": "invalid_final_pv" if proc.returncode == 3 else "checker_failed",
        "detail": (proc.stderr or proc.stdout).strip()[:1000],
    }


def verify_history(checker, sfen, history):
    pattern = r"(?:[1-9][a-i][1-9][a-i]\+?|[PLNSGBR]\*[1-9][a-i])"
    if len(history) > 4096 or any(not isinstance(move, str) or not re.fullmatch(pattern, move) for move in history):
        raise ValueError("invalid history syntax or length")
    try:
        result = subprocess.run(
            [str(checker), "--verify-history", "--sfen", sfen, "--history", " ".join(history)],
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise ValueError("history checker unavailable: " + str(exc)) from exc
    if result.returncode != 0 or not result.stdout.strip().startswith("valid history "):
        raise ValueError("history rejected: " + (result.stderr or result.stdout).strip()[:1000])
    return result.stdout.strip().removeprefix("valid history ")
