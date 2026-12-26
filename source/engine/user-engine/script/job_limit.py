#!/usr/bin/env python3
"""並列数の既定を環境変数 MAX_JOBS までに抑える。明示された値には使わない。"""

from __future__ import annotations

import os
import re
import sys


def cap_jobs(default: int) -> int:
    """`default` と MAX_JOBS の小さいほうを返す。MAX_JOBS が正の整数でなければ `default`。"""
    limit = os.environ.get("MAX_JOBS", "")
    return min(default, int(limit)) if re.fullmatch(r"[1-9][0-9]*", limit) else default


if __name__ == "__main__":
    print(cap_jobs(int(sys.argv[1])))
