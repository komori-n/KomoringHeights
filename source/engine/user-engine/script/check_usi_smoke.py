#!/usr/bin/env python3
"""USI エンジンの起動・`usi`・`isready`・短い詰将棋の `go mate`・`quit` を通すスモークテスト。

標準ライブラリのみを使い、Linux・macOS・Windows（MSYS2 CLANG64 を含む）の CI と手元でそのまま実行できる。
"""

from __future__ import annotations

import argparse
import queue
import re
import subprocess
import sys
import threading
import time
from pathlib import Path

# 5 手詰（R*8e 9e8e R*8f 8e9e 4b5a）。置換表・探索・手順構築を通しつつ数ミリ秒で解ける。
DEFAULT_SFEN = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1"
USI_MOVE_RE = re.compile(r"^(?:[1-9][a-i][1-9][a-i]\+?|[PLNSGBR]\*[1-9][a-i])$")


def _drain_stream(stream, out: queue.Queue[str | None]) -> None:
    try:
        for line in stream:
            out.put(line.rstrip("\r\n"))
    finally:
        out.put(None)


def _drain_stderr(stream, lines: list[str]) -> None:
    for line in stream:
        lines.append(line.rstrip("\r\n"))


def _send(proc: subprocess.Popen[str], command: str, transcript: list[str]) -> None:
    assert proc.stdin is not None
    transcript.append(f"> {command}")
    try:
        proc.stdin.write(command + "\n")
        proc.stdin.flush()
    except (BrokenPipeError, OSError) as exc:
        transcript.append(f"! failed to send '{command}': {exc}")


def _read_until(
    out: queue.Queue[str | None],
    predicate,
    timeout_sec: float,
    transcript: list[str],
) -> tuple[str | None, bool]:
    """条件を満たす行を待つ。`(一致した行または None, EOF に達したか)` を返す。"""
    deadline = time.monotonic() + timeout_sec
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return None, False
        try:
            line = out.get(timeout=remaining)
        except queue.Empty:
            return None, False
        if line is None:
            return None, True
        transcript.append(line)
        if predicate(line):
            return line, False


def is_valid_mate_line(line: str) -> bool:
    if not line.startswith("checkmate "):
        return False
    moves = line.split()[1:]
    if not moves:
        return False
    if moves[0] in {"nomate", "timeout", "notimplemented"}:
        return False
    return all(USI_MOVE_RE.match(move) for move in moves)


def run_smoke(
    engine: Path,
    *,
    sfen: str = DEFAULT_SFEN,
    hash_mb: int = 16,
    threads: int = 1,
    mate_ms: int = 10000,
    timeout_sec: float = 30.0,
    extra_hash_mb: int | None = None,
) -> tuple[bool, str, list[str]]:
    """エンジンを実行し、`(成功したか, 要約またはエラー理由, 入出力ログ)` を返す。"""
    transcript: list[str] = []
    stderr_lines: list[str] = []

    try:
        proc = subprocess.Popen(
            [str(engine)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
        )
    except OSError as exc:
        return False, f"failed to launch {engine}: {exc}", transcript

    out_queue: queue.Queue[str | None] = queue.Queue()
    stdout_thread = threading.Thread(target=_drain_stream, args=(proc.stdout, out_queue), daemon=True)
    stderr_thread = threading.Thread(target=_drain_stderr, args=(proc.stderr, stderr_lines), daemon=True)
    stdout_thread.start()
    stderr_thread.start()

    def close_streams(p: subprocess.Popen[str]) -> None:
        for stream in (p.stdin, p.stdout, p.stderr):
            if stream is not None:
                try:
                    stream.close()
                except OSError:
                    pass

    def abort(reason: str) -> tuple[bool, str, list[str]]:
        if proc.poll() is None:
            proc.kill()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        stdout_thread.join(timeout=2)
        stderr_thread.join(timeout=2)
        close_streams(proc)
        rc = proc.poll()
        suffix = f" (exit_code={rc})" if rc is not None else ""
        if stderr_lines:
            transcript.extend(f"stderr: {line}" for line in stderr_lines)
        return False, f"{reason}{suffix}", transcript

    # 1. usi -> usiok
    _send(proc, "usi", transcript)
    line, eof = _read_until(out_queue, lambda s: s == "usiok", timeout_sec, transcript)
    if line is None:
        if eof:
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
            return abort("engine exited before usiok")
        return abort(f"timed out waiting for usiok ({timeout_sec}s)")

    if not any(s.startswith("id name ") for s in transcript):
        return abort("missing 'id name' in usi output")

    def run_ready_and_mate(current_hash: int) -> tuple[str | None, str | None]:
        _send(proc, f"setoption name USI_Hash value {current_hash}", transcript)
        _send(proc, f"setoption name Threads value {threads}", transcript)
        _send(proc, "isready", transcript)
        ready, ready_eof = _read_until(out_queue, lambda s: s == "readyok", timeout_sec, transcript)
        if ready is None:
            if ready_eof:
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
                return None, "engine exited before readyok"
            return None, f"timed out waiting for readyok ({timeout_sec}s)"

        _send(proc, f"position sfen {sfen}", transcript)
        _send(proc, f"go mate {mate_ms}", transcript)
        mate_timeout = max(timeout_sec, mate_ms / 1000.0 + 15.0)
        mate_line, mate_eof = _read_until(out_queue, lambda s: s.startswith("checkmate "), mate_timeout, transcript)
        if mate_line is None:
            if mate_eof:
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
                return None, "engine exited before checkmate"
            return None, f"timed out waiting for checkmate ({mate_timeout}s)"
        if not is_valid_mate_line(mate_line):
            return None, f"engine did not return a mate sequence: {mate_line!r}"
        return mate_line, None

    mate_line, error = run_ready_and_mate(hash_mb)
    if error is not None:
        return abort(error)

    if extra_hash_mb is not None:
        mate_line, error = run_ready_and_mate(extra_hash_mb)
        if error is not None:
            return abort(error)

    # quit -> clean exit
    _send(proc, "quit", transcript)
    try:
        rc = proc.wait(timeout=timeout_sec)
    except subprocess.TimeoutExpired:
        return abort(f"timed out waiting for engine exit after quit ({timeout_sec}s)")

    stdout_thread.join(timeout=2)
    stderr_thread.join(timeout=2)
    close_streams(proc)
    if stderr_lines:
        transcript.extend(f"stderr: {line}" for line in stderr_lines)
    if rc != 0:
        return False, f"engine exited with non-zero status after quit: {rc}", transcript

    assert mate_line is not None
    return True, f"ok: {mate_line}", transcript


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="USI エンジンの起動と短い詰将棋のスモークテストを実行する。")
    parser.add_argument("engine", type=Path, help="検査するエンジン実行ファイルのパス")
    parser.add_argument("--sfen", default=DEFAULT_SFEN, help="検証に使う詰将棋の SFEN")
    parser.add_argument("--hash-mb", type=int, default=16, help="USI_Hash の設定値 [MB]")
    parser.add_argument(
        "--extra-hash-mb", type=int, default=None, help="追加で USI_Hash を変えて再 isready・探索する値 [MB]"
    )
    parser.add_argument("--threads", type=int, default=1, help="Threads の設定値")
    parser.add_argument("--mate-ms", type=int, default=10000, help="go mate に渡す制限時間 [ms]")
    parser.add_argument("--timeout-sec", type=float, default=30.0, help="各応答・終了の待ち上限 [秒]")
    parser.add_argument("--verbose", action="store_true", help="成功時にも入出力ログを表示する")
    args = parser.parse_args(argv)

    ok, summary, transcript = run_smoke(
        args.engine,
        sfen=args.sfen,
        hash_mb=args.hash_mb,
        threads=args.threads,
        mate_ms=args.mate_ms,
        timeout_sec=args.timeout_sec,
        extra_hash_mb=args.extra_hash_mb,
    )
    if not ok:
        print(f"FAIL ({args.engine}): {summary}", file=sys.stderr)
        for line in transcript:
            print(f"  {line}", file=sys.stderr)
        return 1
    print(f"PASS ({args.engine}): {summary}")
    if args.verbose:
        for line in transcript:
            print(f"  {line}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
