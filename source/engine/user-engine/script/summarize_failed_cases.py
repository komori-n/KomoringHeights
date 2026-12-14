#!/usr/bin/env python3
"""run_usi_cases.py の JSONL 出力から失敗 case を1行ずつ出す。"""

import json
import sys


def main() -> int:
    label = sys.argv[1]
    for line in sys.stdin:
        try:
            rec = json.loads(line)
        except ValueError:
            continue
        if rec.get("status") not in (None, "pass", "timeout") and "name" in rec:
            reasons = ",".join(rec.get("reasons") or []) or "unknown"
            print(f"FAILED {label} {rec['name']}: {reasons}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
