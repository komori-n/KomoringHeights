#!/usr/bin/env python3
"""commit で足した行に `docs/dev/glossary.md` の禁止表記があれば止める。

禁止表記の一覧は用語集の「確定済みの完全一致リスト」表が正本で、この検査は表を直接読む。
既存の行は見ず、staged の diff の追加行だけを対象にする。対象は Markdown 本文と C++ コメントで、
インラインコードとコードフェンスの中は見ない。誤検知は用語集の表から外して直す。
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[4]
GLOSSARY = Path("source/engine/user-engine/docs/dev/glossary.md")
SECTION = "### 確定済みの完全一致リスト"
PENDING_MARK = "完了後に有効化"
FIRST_USE_RE = re.compile(r"初出説明「(.+?)」を除く")
HUNK_RE = re.compile(r"^@@ -\S+ \+(\d+)(?:,(\d+))? @@")
CODE_SPAN_RE = re.compile(r"`[^`\n]*`")
CPP_SUFFIXES = {".cpp", ".hpp", ".h"}


class Rule:
    def __init__(self, banned: str, official: str, exempt: list[str]):
        self.banned = banned
        self.official = official
        self.exempt = exempt


def _cell_code(cell: str) -> str | None:
    match = re.fullmatch(r"\s*`([^`]+)`\s*", cell)
    return match.group(1) if match else None


def parse_rules(glossary_text: str) -> list[Rule]:
    """完全一致リストの表から有効な規則を読む。「完了後に有効化」付きの行は除く。"""
    rules: list[Rule] = []
    in_section = False
    for line in glossary_text.splitlines():
        if line.startswith("#"):
            in_section = line.strip() == SECTION
            continue
        if not in_section or not line.startswith("|"):
            continue
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if len(cells) != 3:
            continue
        banned, official = _cell_code(cells[0]), _cell_code(cells[1])
        if banned is None or official is None or PENDING_MARK in cells[2]:
            continue
        exempt = FIRST_USE_RE.findall(cells[2])
        rules.append(Rule(banned, official, exempt))
    return rules


def fence_lines(content: str) -> set[int]:
    """コードフェンスの内側（フェンス行を含む）の 1 始まりの行番号を返す。"""
    inside = False
    result: set[int] = set()
    for number, line in enumerate(content.splitlines(), 1):
        if line.lstrip().startswith(("```", "~~~")):
            inside = not inside
            result.add(number)
        elif inside:
            result.add(number)
    return result


def prose_of(line: str, is_cpp: bool) -> str:
    """検査対象の自然文を返す。対象外なら空文字列。"""
    if is_cpp:
        stripped = line.lstrip()
        if stripped.startswith(("*", "/*")):
            text = stripped
        elif "//" in line and line.split("//", 1)[0].count('"') % 2 == 0:
            text = line.split("//", 1)[1]
        else:
            return ""
    else:
        text = line
    return text


def violations_in_line(prose: str, rules: list[Rule]) -> list[Rule]:
    hits = []
    for rule in rules:
        text = prose
        for phrase in rule.exempt:
            text = text.replace(phrase, "")
        text = CODE_SPAN_RE.sub("", text.replace(rule.official, ""))
        if rule.banned in text:
            hits.append(rule)
    return hits


def added_lines(paths: list[str]) -> dict[str, list[int]]:
    diff = subprocess.run(
        ["git", "diff", "--cached", "-U0", "--no-color", "--no-ext-diff", "--", *paths],
        capture_output=True,
        text=True,
        check=True,
        cwd=REPO_ROOT,
    ).stdout
    return parse_added(diff)


def parse_added(diff: str) -> dict[str, list[int]]:
    result: dict[str, list[int]] = {}
    path = None
    number = 0
    for line in diff.splitlines():
        if line.startswith("+++ "):
            path = line[6:] if line.startswith("+++ b/") else None
            if path is not None:
                result.setdefault(path, [])
        elif line.startswith("@@"):
            match = HUNK_RE.match(line)
            number = int(match.group(1)) if match else 0
        elif line.startswith("+") and path is not None:
            result[path].append(number)
            number += 1
    return result


def staged_content(path: str) -> str:
    return subprocess.run(["git", "show", f":{path}"], capture_output=True, text=True, check=True, cwd=REPO_ROOT).stdout


def check(rules: list[Rule], added: dict[str, list[int]], read) -> list[str]:
    problems = []
    for path, numbers in sorted(added.items()):
        suffix = Path(path).suffix
        if path == str(GLOSSARY) or suffix not in CPP_SUFFIXES | {".md"}:
            continue
        is_cpp = suffix in CPP_SUFFIXES
        content = read(path)
        lines = content.splitlines()
        fenced = set() if is_cpp else fence_lines(content)
        for number in numbers:
            if number in fenced or not 1 <= number <= len(lines):
                continue
            for rule in violations_in_line(prose_of(lines[number - 1], is_cpp), rules):
                problems.append(f"{path}:{number}: `{rule.banned}` は使わない。正式な表記は `{rule.official}`")
    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="*")
    args = parser.parse_args()
    if not args.files:
        return 0
    rules = parse_rules((REPO_ROOT / GLOSSARY).read_text())
    problems = check(rules, added_lines(args.files), staged_content)
    for problem in problems:
        print(problem, file=sys.stderr)
    if problems:
        print(
            "用語集 source/engine/user-engine/docs/dev/glossary.md の禁止表記です。誤検知なら用語集の完全一致リストから外してください。",
            file=sys.stderr,
        )
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
