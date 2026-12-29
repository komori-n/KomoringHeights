"""Shared USI process I/O, info-line parsing, and small argument helpers for script tools."""

from __future__ import annotations

import argparse
import queue
import subprocess
import time
from pathlib import Path
from typing import Any, Callable

import yaml


def parse_bool(value: str) -> str:
    lowered = value.lower()
    if lowered in {"1", "true", "yes", "on"}:
        return "true"
    if lowered in {"0", "false", "no", "off"}:
        return "false"
    raise argparse.ArgumentTypeError(f"invalid bool: {value}")


def parse_indices(value: str) -> set[int]:
    indices: set[int] = set()
    for part in value.split(","):
        if "-" in part:
            first, last = part.split("-", 1)
            indices.update(range(int(first), int(last) + 1))
        elif part:
            indices.add(int(part))
    return indices


def option_value(value: Any) -> str:
    if isinstance(value, bool):
        return "true" if value else "false"
    return str(value)


def send(proc: subprocess.Popen[str], command: str, lines: list[str]) -> None:
    assert proc.stdin is not None
    lines.append(f"> {command}")
    try:
        proc.stdin.write(command + "\n")
        proc.stdin.flush()
    except (BrokenPipeError, OSError):
        lines.append(f"! failed to send: {command}")


def enqueue_output(proc: subprocess.Popen[str], out: queue.Queue[str | None]) -> None:
    assert proc.stdout is not None
    for line in proc.stdout:
        out.put(line.rstrip("\n"))
    out.put(None)


# usiok と readyok を待つ上限。engine が終了すれば read_until は待たずに None を返すので、止まった engine を見限るためだけに使う。
# 置換表の確保と消去は機械が混むと10倍以上に延びるため、所要時間の見積もりから短く決めない。
HANDSHAKE_TIMEOUT_SEC = 600.0


def read_until(
    out: queue.Queue[str | None],
    predicate: Callable[[str], bool],
    timeout_sec: float,
    lines: list[str],
) -> str | None:
    deadline = time.monotonic() + timeout_sec
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return None
        try:
            line = out.get(timeout=remaining)
        except queue.Empty:
            return None
        if line is None:
            break
        lines.append(line)
        if predicate(line):
            return line
    return None


def last_info_value(lines: list[str], key: str) -> int | None:
    token = f" {key} "
    value = None
    for line in lines:
        if not line.startswith("info ") or token not in line:
            continue
        parts = line.split()
        try:
            value = int(parts[parts.index(key) + 1])
        except (ValueError, IndexError):
            pass
    return value


def read_yaml(path: Path) -> Any:
    with path.open(encoding="utf-8") as f:
        return yaml.safe_load(f)


def normalize_sfen_line(line: str) -> str | None:
    sfen = line.strip()
    if not sfen or sfen.startswith("#"):
        return None
    if sfen.startswith("position sfen "):
        sfen = sfen.removeprefix("position sfen ")
    if " moves " in sfen:
        sfen = sfen.split(" moves ", 1)[0]
    return sfen


class HelpFormatter(
    argparse.ArgumentDefaultsHelpFormatter,
    argparse.RawDescriptionHelpFormatter,
):
    """Argparse formatter that keeps examples readable and hides ``default: None``."""

    def _get_help_string(self, action: argparse.Action) -> str:
        if action.default is None:
            return action.help or ""
        return super()._get_help_string(action)
