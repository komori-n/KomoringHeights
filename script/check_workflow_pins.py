#!/usr/bin/env python3
"""GitHub Actions の workflow が action を commit SHA で、container image を digest で固定しているか検査する。

action は `owner/repo@<40 桁の SHA>  # v1.2.3` の形にし、版のコメントで元の tag を残す。tag や branch で
指定すると、tag の付け替えで中身が黙って変わるため落とす。`./` で始まる repo 内の action は対象外。
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
USES_LINE = re.compile(r"^\s*(?:-\s+)?uses:\s*(?P<value>[^\s#]+)\s*(?:#\s*(?P<comment>.*?))?\s*$")
IMAGE_LINE = re.compile(r"^\s*(?:-\s+)?(?:container|image):\s*(?P<value>\S[^#]*?)\s*(?:#.*)?$")
PINNED_ACTION = re.compile(r"[\w.-]+/[\w./-]+@[0-9a-f]{40}")
VERSION_COMMENT = re.compile(r"v\d+(?:\.\d+)*")
PINNED_IMAGE = re.compile(r"\S+@sha256:[0-9a-f]{64}")


def check_workflow(path: Path) -> list[str]:
    errors = []
    for line_number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        where = f"{path}:{line_number}"
        if match := USES_LINE.fullmatch(line):
            value = match.group("value")
            if value.startswith("./"):
                continue
            if value.startswith("docker://"):
                if not PINNED_IMAGE.fullmatch(value.removeprefix("docker://")):
                    errors.append(f"{where}: {value} の image を @sha256: の digest で固定していない")
                continue
            if not PINNED_ACTION.fullmatch(value):
                errors.append(f"{where}: {value} を 40 桁の commit SHA で固定していない")
            elif not VERSION_COMMENT.fullmatch(match.group("comment") or ""):
                errors.append(f"{where}: {value} の版を `# v1.2.3` の形のコメントで残す必要がある")
        elif match := IMAGE_LINE.fullmatch(line):
            value = match.group("value")
            # `container:` の下に `image:` を書く形では、`container:` の行に値がない。
            if value.startswith("${{"):
                errors.append(f"{where}: image を式で指定すると固定を検査できない")
            elif not PINNED_IMAGE.fullmatch(value):
                errors.append(f"{where}: {value} を @sha256: の digest で固定していない")
    return errors


def main(argv: list[str]) -> int:
    paths = [Path(arg) for arg in argv] if argv else sorted((ROOT / ".github" / "workflows").glob("*.y*ml"))
    errors = [error for path in paths for error in check_workflow(path)]
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
