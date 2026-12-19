"""目録・索引・文書の参照と `srcs/komori` の方針を検査する。

検査関数は検査対象の根を引数に取る。単体テストは一時ディレクトリに違反を作って失敗を確かめる。
"""

import ast
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock

USER_ENGINE = Path(__file__).resolve().parents[1]
REPO_ROOT = USER_ENGINE.parents[2]

# 目録に載せない script/ 直下のファイル。子ディレクトリは自身の README.md を目録にする。
# `.pytest_cache` は子ディレクトリで pytest を実行すると作られる。
CATALOG_IGNORED = {"README.md", "__pycache__", ".pytest_cache"}

# 「問題固有の名前」「SFEN 文字列リテラル」の例外。理由を付け、件数を増やさない（lint-baseline.json の趣旨）。
SRCS_LITERAL_ALLOWED: dict[str, str] = {}

# 文書中の path 参照を探す根の候補（文書は repo ルート基準と user-engine 基準が混在する）
PATH_ROOTS_RELATIVE = [
    "",
    "source/engine/user-engine",
    "source/engine/user-engine/script",
    "source/engine/user-engine/docs",
    "source/engine/user-engine/docs/dev",
]
# 生成物・untracked・実行時に決まる path は検査しない
PATH_SKIP_PREFIXES = ("local/", "obj/", "test_obj/", "/", "~")

# 検査から外す path 表記（文書名 -> {表記: 理由}）。実在する path の参照には使わない。
PLACEHOLDER_ALLOWED: dict[str, dict[str, str]] = {}

MAKE_TARGET_RE = re.compile(r"`make ((?:-j\S+ )?)([a-z][a-z0-9-]*)")
BACKTICK_RE = re.compile(r"`([^`\n]+)`")
PATH_RE = re.compile(r"^[A-Za-z0-9_.\-/]+$")
PATH_EXTS = (".py", ".md", ".json", ".txt", ".cpp", ".hpp", ".yaml", ".yml", ".sh", ".h")
SFEN_LITERAL_RE = re.compile(r'"[^"\n]*(?:[lnsgkrbpLNSGKRBP1-9+]+/){6,}[lnsgkrbpLNSGKRBP1-9+]+[^"\n]*"')


def catalog_rows(readme: Path) -> dict[str, bool]:
    """README の表から {ファイル名: 「テスト」列が ○ か} を返す。"""
    rows = {}
    for line in readme.read_text().splitlines():
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if line.startswith("| `") and len(cells) == 3:
            rows[cells[0].strip("`")] = cells[2].startswith("○")
    return rows


def check_script_catalog(script_dir: Path) -> list[str]:
    readme = (script_dir / "README.md").read_text()
    rows = catalog_rows(script_dir / "README.md")
    # run_local_* は手元向けなので、目録には載せない。
    files = {
        p.name
        for p in script_dir.iterdir()
        if p.name not in CATALOG_IGNORED and not p.is_dir() and not p.match("run_local_*")
    }
    # 表の行に無くても、README のどこかに `名前` で載っていればよい（補助データ・単独のテストなど）。
    # `foo_test.py` は対の `foo.py` の「テスト」列で表す。
    paired = {n for n in files if n.endswith("_test.py") and n[: -len("_test.py")] + ".py" in files}
    problems = [f"目録に無い: {n}" for n in sorted(files - paired) if f"`{n}`" not in readme and n not in rows]
    problems += [f"実在しない: {n}" for n in sorted(rows.keys() - files)]
    for name in sorted(rows.keys() & files):
        has_test = name.endswith(".py") and name[:-3] + "_test.py" in files
        if has_test != rows[name]:
            problems.append(f"「テスト」列が実態と違う: {name} (列={rows[name]}, 実際={has_test})")
    return problems


def script_subdirs(script_dir: Path) -> list[Path]:
    """script/ の子ディレクトリ。無い checkout もある。"""
    return sorted(p for p in script_dir.iterdir() if p.is_dir() and p.name not in CATALOG_IGNORED)


def check_docs_index(docs_dir: Path, skip: tuple[str, ...] = ()) -> list[str]:
    """`docs_dir/README.md` に、配下の全ファイルが載っているかを調べる。`skip` は対象外の下位ディレクトリ。"""
    index = (docs_dir / "README.md").read_text()
    files = (p.relative_to(docs_dir) for p in sorted(docs_dir.rglob("*")) if p.is_file())
    return [
        f"{docs_dir.name}/README.md に無い: {rel.as_posix()}"
        for rel in files
        if rel.as_posix() != "README.md" and rel.parts[0] not in skip and rel.as_posix() not in index
    ]


def make_targets(*makefiles: Path) -> set[str]:
    targets = set()
    for makefile in makefiles:
        for line in makefile.read_text().splitlines():
            if line.startswith(".PHONY:"):
                targets.update(line.split(":", 1)[1].split())
            m = re.match(r"^([a-z][a-z0-9-]*)\s*:(?!=)", line)
            if m:
                targets.add(m.group(1))
    return targets


def check_doc_references(docs: list[Path], repo_root: Path, targets: set[str]) -> list[str]:
    problems = []
    for doc in docs:
        text = doc.read_text()
        for m in MAKE_TARGET_RE.finditer(text):
            if m.group(2) not in targets:
                problems.append(f"{doc.name}: 存在しない make ターゲット `{m.group(2)}`")
        for token in BACKTICK_RE.findall(text):
            if " " in token or not PATH_RE.match(token) or "/" not in token or token.startswith(PATH_SKIP_PREFIXES):
                continue
            if not (token.endswith(PATH_EXTS) or token.endswith("/")):
                continue
            if token in PLACEHOLDER_ALLOWED.get(doc.name, {}):
                continue
            if not any((repo_root / base / token).exists() for base in PATH_ROOTS_RELATIVE):
                problems.append(f"{doc.name}: 存在しない path `{token}`")
    return sorted(set(problems))


def fixture_names(integration_dir: Path) -> set[str]:
    names = set()
    for path in integration_dir.glob("*.yaml"):
        names.update(re.findall(r"^\s*-?\s*name:\s*(\S+)\s*$", path.read_text(), re.M))
    return names


def check_subdir_import_direction(script_dir: Path) -> list[str]:
    """直下の script が子ディレクトリの module を import していれば返す(子ディレクトリが無い checkout でも動くように)。"""
    owners = {p.stem: d.name for d in script_subdirs(script_dir) for p in d.glob("*.py")}
    problems = []
    for path in sorted(script_dir.glob("*.py")):
        for node in ast.walk(ast.parse(path.read_text())):
            if isinstance(node, ast.Import):
                names = [alias.name for alias in node.names]
            elif isinstance(node, ast.ImportFrom) and node.level == 0 and node.module:
                names = [node.module]
            else:
                continue
            problems += [
                f"{path.name}: {owners[n.split('.')[0]]}/ の {n} を import する"
                for n in names
                if n.split(".")[0] in owners
            ]
    return problems


SCRIPT_SUBDIR_INCLUDE_RE = re.compile(r'^\s*#include\s*["<][^">]*\bscript/[^/">]+/')


def check_cpp_subdir_includes(tests_dir: Path) -> list[str]:
    """C++ テストが script/ の子ディレクトリのファイルを取り込んでいれば返す(子ディレクトリが無い checkout でも `make test` が build できるように)。"""
    return [
        f"{path.relative_to(tests_dir).as_posix()}:{i}: script/ の子ディレクトリを取り込む"
        for path in sorted(p for p in tests_dir.rglob("*") if p.suffix in (".cpp", ".hpp", ".h"))
        for i, line in enumerate(path.read_text().splitlines(), 1)
        if SCRIPT_SUBDIR_INCLUDE_RE.match(line)
    ]


def check_srcs_literals(srcs: Path, names: set[str], allowed: dict[str, str]) -> list[str]:
    problems = []
    for path in sorted(p for p in srcs.rglob("*") if p.suffix in (".cpp", ".hpp", ".h")):
        rel = str(path.relative_to(srcs))
        if rel in allowed:
            continue
        text = path.read_text()
        problems += [f"{rel}: SFEN リテラル {m.group(0)[:40]}" for m in SFEN_LITERAL_RE.finditer(text)]
        problems += [f'{rel}: fixture 名 "{n}"' for n in sorted(names) if f'"{n}"' in text]
    return problems


class RealTreePolicyTest(unittest.TestCase):
    def test_script_catalog(self):
        for script_dir in [USER_ENGINE / "script", *script_subdirs(USER_ENGINE / "script")]:
            self.assertEqual(check_script_catalog(script_dir), [], script_dir.name)

    def test_script_does_not_depend_on_subdirs(self):
        self.assertEqual(check_subdir_import_direction(USER_ENGINE / "script"), [])
        self.assertEqual(check_cpp_subdir_includes(USER_ENGINE / "tests"), [])

    def test_docs_index(self):
        docs = USER_ENGINE / "docs"
        self.assertEqual(check_docs_index(docs, skip=("dev",)), [])
        # docs/dev/ の索引が無い checkout でも通す。
        if (docs / "dev" / "README.md").is_file():
            self.assertEqual(check_docs_index(docs / "dev", skip=("private",)), [])

    def test_doc_references(self):
        targets = make_targets(USER_ENGINE / "Makefile", REPO_ROOT / "source" / "Makefile")
        docs = sorted(REPO_ROOT.glob("*.md")) + [USER_ENGINE / "script" / "README.md"]
        docs += [d / "README.md" for d in script_subdirs(USER_ENGINE / "script")]
        # private ディレクトリの文書は untracked の置き場を指すので検査しない。
        docs += sorted(p for p in (USER_ENGINE / "docs").rglob("*.md") if p.parent.name != "private")
        self.assertEqual(check_doc_references(docs, REPO_ROOT, targets), [])

    def test_srcs_have_no_problem_specific_literals(self):
        names = fixture_names(USER_ENGINE / "tests" / "integration")
        self.assertTrue(names, "fixture 名を1件も読めない（検査が空振りしている）")
        self.assertEqual(check_srcs_literals(USER_ENGINE / "srcs" / "komori", names, SRCS_LITERAL_ALLOWED), [])

    def test_allowed_literals_are_empty(self):
        self.assertEqual(SRCS_LITERAL_ALLOWED, {}, "例外を足すときは理由を付けて基準値を見直す")


class InjectedViolationTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)

    def write(self, rel: str, text: str = "") -> Path:
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def test_script_catalog_detects_violations(self):
        header = "| ツール | 用途 | テスト |\n| --- | --- | --- |\n"
        self.write("script/README.md", header + "| `a.py` | x | ○ |\n| `b.py` | x | |\n| `gone.py` | x | |\n")
        for name in ("a.py", "b.py", "b_test.py", "c.py", "d_test.py"):
            self.write(f"script/{name}")
        problems = "\n".join(check_script_catalog(self.root / "script"))
        self.assertIn("目録に無い: c.py", problems)
        self.assertIn("目録に無い: d_test.py", problems)
        self.assertIn("実在しない: gone.py", problems)
        self.assertIn("「テスト」列が実態と違う: a.py", problems)
        self.assertIn("「テスト」列が実態と違う: b.py", problems)

    def test_script_catalog_accepts_consistent_tree(self):
        header = "| ツール | 用途 | テスト |\n| --- | --- | --- |\n"
        self.write("script/README.md", header + "| `a.py` | x | ○ |\n| `b.sh` | x | |\n")
        for name in ("a.py", "a_test.py", "b.sh"):
            self.write(f"script/{name}")
        self.assertEqual(check_script_catalog(self.root / "script"), [])

    def test_subdir_import_direction_detects_reverse_import(self):
        self.write("script/sub/helper.py")
        self.write("script/a.py", "import json\nfrom helper import x\n")
        self.write("script/b.py", "import tooling\n")
        self.assertEqual(check_subdir_import_direction(self.root / "script"), ["a.py: sub/ の helper を import する"])

    def test_cpp_subdir_includes_detects_include(self):
        self.write("tests/a_test.cpp", '#include <x>\n#include "../script/sub/p.cpp"\n')
        self.write("tests/b_test.cpp", '#include "../script/p.cpp"\n')
        self.assertEqual(
            check_cpp_subdir_includes(self.root / "tests"), ["a_test.cpp:2: script/ の子ディレクトリを取り込む"]
        )

    def test_script_catalog_ignores_subdirs(self):
        header = "| ツール | 用途 | テスト |\n| --- | --- | --- |\n"
        self.write("script/README.md", header + "| `a.py` | x | |\n")
        self.write("script/a.py")
        self.write("script/sub/b.py")
        self.assertEqual(check_script_catalog(self.root / "script"), [])
        self.assertEqual(script_subdirs(self.root / "script"), [self.root / "script" / "sub"])

    def test_docs_index_detects_missing_entry(self):
        self.write("docs/README.md", "- [A.md](A.md)\n")
        self.write("docs/A.md")
        self.write("docs/B.md")
        self.assertEqual(check_docs_index(self.root / "docs"), ["docs/README.md に無い: B.md"])

    def test_doc_references_detect_missing_target_and_path(self):
        doc = self.write("X.md", "`make nosuch` と `make test` と `script/gone.py` と `script/ok.py`\n")
        self.write("script/ok.py")
        problems = check_doc_references([doc], self.root, {"test"})
        self.assertEqual(len(problems), 2)
        self.assertTrue(any("nosuch" in p for p in problems))
        self.assertTrue(any("script/gone.py" in p for p in problems))

    def test_doc_references_honor_placeholder_allowlist(self):
        doc = self.write("docs/X.md", "`out/runNN/` と `out/other/`\n")
        with mock.patch.dict(PLACEHOLDER_ALLOWED, {"X.md": {"out/runNN/": "雛形"}}):
            problems = check_doc_references([doc], self.root, set())
        self.assertEqual(len(problems), 1)
        self.assertIn("out/other/", problems[0])

    def test_srcs_literals_detect_fixture_name_and_sfen(self):
        srcs = self.root / "srcs"
        self.write("srcs/a.cpp", 'auto n = "rank25-completed-witness";\n')
        self.write("srcs/b.cpp", 'auto s = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1";\n')
        self.write("srcs/c.cpp", 'auto s = "tt_dump sfen ";\n')
        problems = check_srcs_literals(srcs, {"rank25-completed-witness"}, {})
        self.assertEqual(len(problems), 2)
        self.assertTrue(any(p.startswith("a.cpp") for p in problems))
        self.assertTrue(any(p.startswith("b.cpp") for p in problems))

    def test_srcs_literals_allow_listed_file_only(self):
        srcs = self.root / "srcs"
        self.write("srcs/b.cpp", 'auto s = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1";\n')
        self.assertEqual(check_srcs_literals(srcs, set(), {"b.cpp": "理由"}), [])


if __name__ == "__main__":
    unittest.main()
