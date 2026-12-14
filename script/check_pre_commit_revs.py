#!/usr/bin/env python3
"""外部 pre-commit hook の rev が完全な commit SHA か検査する。"""

import re
import sys
from pathlib import Path

FULL_COMMIT_SHA = re.compile(r"[0-9a-f]{40}")
REPO_LINE = re.compile(r"^\s*-\s+repo:\s*(\S+)\s*$")
REV_LINE = re.compile(r"^\s+rev:\s*(\S+)\s*$")
FROZEN_COMMENT = re.compile(r"^\s*frozen:\s*(\S+)\s*$")


def check_config(config_path: Path) -> list[str]:
    repos: list[dict[str, object]] = []
    current_repo: dict[str, object] | None = None

    for line_number, line in enumerate(config_path.read_text().splitlines(), start=1):
        config, _, comment = line.partition("#")
        if match := REPO_LINE.fullmatch(config):
            current_repo = {
                "name": match.group(1),
                "line": line_number,
                "rev": None,
                "frozen": None,
            }
            repos.append(current_repo)
        elif current_repo is not None and (match := REV_LINE.fullmatch(config)):
            current_repo["rev"] = match.group(1)
            current_repo["frozen"] = frozen.group(1) if (frozen := FROZEN_COMMENT.fullmatch(comment)) else None

    errors = []
    for repo in repos:
        if repo["name"] == "local":
            continue
        if not isinstance(repo["rev"], str) or not FULL_COMMIT_SHA.fullmatch(repo["rev"]):
            errors.append(f"{config_path}:{repo['line']}: {repo['name']} の rev は完全な commit SHA ではない")
        if not isinstance(repo["frozen"], str):
            errors.append(f"{config_path}:{repo['line']}: {repo['name']} の元 tag を # frozen: で残す必要がある")
    return errors


def main() -> int:
    config_path = (
        Path(sys.argv[1]) if len(sys.argv) == 2 else Path(__file__).resolve().parents[1] / ".pre-commit-config.yaml"
    )
    errors = check_config(config_path)
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
