#!/usr/bin/env python3
"""Path helpers for user-engine tooling."""

from __future__ import annotations

from pathlib import Path


def find_repo_root(start: Path | None = None) -> Path:
    current = (start or Path(__file__)).resolve()
    if current.is_file():
        current = current.parent

    for path in (current, *current.parents):
        if (path / ".git").exists() and (path / "source" / "engine" / "user-engine").is_dir():
            return path

    raise RuntimeError(f"failed to locate repository root from {current}")


REPO_ROOT = find_repo_root()
USER_ENGINE_ROOT = REPO_ROOT / "source" / "engine" / "user-engine"
TOOL_SCRIPT_DIR = USER_ENGINE_ROOT / "script"
