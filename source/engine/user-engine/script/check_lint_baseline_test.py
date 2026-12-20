#!/usr/bin/env python3
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import check_lint_baseline as target

# このファイル自身が抑制コメントとして数えられないよう、記法は連結で組み立てる。
NOLINT = "NOLINT" + "NEXTLINE(foo)"
NOQA = "# no" + "qa: F401"


def write(root: Path, rel: str, text: str) -> None:
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def sample_tree(root: Path) -> list[str]:
    write(root, "srcs/a.cpp", f"// {NOLINT}\nint a;\n// check-file-lines: ignore 理由\n")
    write(root, "srcs/b.hpp", "// NOLINT" + "BEGIN(x)\nint b;\n// NOLINT" + "END\n")
    write(root, "script/c.py", f"import x  {NOQA}\n")
    write(root, "script/d.sh", "# shellcheck disable=SC2206\n")
    write(root, "docs/e.md", "<!-- markdownlint-disable MD024 -->\n")
    write(root, "Makefile", "TSAN_EXCLUDED_GTESTS := A.b:C.d\n")
    # 説明文書や文字列中の言及は数えない。
    write(root, "docs/f.md", f"`{NOLINT}` や `check-file-lines: ignore` の書き方\n")
    write(root, "script/g.py", f's = "{NOQA}"\n')
    write(root, "tests/h.cpp", "// check-file-lines: ignore srcs 以外は対象外\n")
    return [
        "srcs/a.cpp",
        "srcs/b.hpp",
        "script/c.py",
        "script/d.sh",
        "docs/e.md",
        "Makefile",
        "docs/f.md",
        "tests/h.cpp",
    ]


class MeasureTest(unittest.TestCase):
    def test_counts_each_kind_and_ignores_prose_mentions(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            counts = target.measure(root, sample_tree(root))
        self.assertEqual(
            counts,
            {
                "nolint": 2,  # NEXTLINE 1 + BEGIN 1 (END は数えない)。docs/f.md の言及は数えない
                "check_file_lines_ignore": 1,
                "markdownlint_disable": 1,
                "shellcheck_disable": 1,
                "noqa": 1,  # script/g.py は対象外 (一覧に無い)
                "tsan_excluded_gtests": 2,
            },
        )


class CompareTest(unittest.TestCase):
    BASE = dict.fromkeys(target.ALL_KEYS, 3)

    def measured(self, **changes: int) -> dict[str, int]:
        return {**{k: 3 for k in target.MEASURED_KEYS}, **changes}

    def test_equal_passes(self):
        self.assertEqual(target.compare(self.measured(), self.BASE), ([], []))

    def test_increase_fails(self):
        errors, notices = target.compare(self.measured(nolint=4), self.BASE)
        self.assertEqual(len(errors), 1)
        self.assertIn("nolint", errors[0])
        self.assertEqual(notices, [])

    def test_decrease_passes_with_notice(self):
        errors, notices = target.compare(self.measured(noqa=1), self.BASE)
        self.assertEqual(errors, [])
        self.assertEqual(len(notices), 1)
        self.assertIn("noqa", notices[0])


class BaselineFileTest(unittest.TestCase):
    def write_baseline(self, tmp: str, counts: object) -> Path:
        path = Path(tmp) / "lint-baseline.json"
        path.write_text(json.dumps({"counts": counts}), encoding="utf-8")
        return path

    def test_roundtrip(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "lint-baseline.json"
            counts = {k: i for i, k in enumerate(target.ALL_KEYS)}
            target.write_baseline(counts, path)
            self.assertEqual(target.load_baseline(path), counts)

    def test_rejects_missing_unknown_and_non_integer_kinds(self):
        full = dict.fromkeys(target.ALL_KEYS, 1)
        with tempfile.TemporaryDirectory() as tmp:
            for bad in (
                {k: v for k, v in full.items() if k != "noqa"},
                {**full, "other": 1},
                {**full, "noqa": "1"},
                {**full, "noqa": -1},
                {**full, "noqa": True},
            ):
                with self.assertRaises(ValueError, msg=str(bad)):
                    target.load_baseline(self.write_baseline(tmp, bad))


class ListTrackedFilesTest(unittest.TestCase):
    def test_paths_stay_relative_to_root_under_git_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
            write(repo, "sub/a.py", "x\n")
            subprocess.run(["git", "add", "."], cwd=repo, check=True)
            with patch.dict(os.environ, {"GIT_DIR": str(repo / ".git")}):
                self.assertEqual(target.list_tracked_files(repo / "sub"), ["a.py"])

    def test_rebase_conflict_deduplicates_unmerged_paths(self):
        """rebase の衝突中で stage ごとに同じパスが並んでも重複せず、nolint 件数が水増しされない。"""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            def git(*args: str, check: bool = True) -> subprocess.CompletedProcess:
                return subprocess.run(["git", *args], cwd=root, capture_output=True, text=True, check=check)

            git("init", "-q", "-b", "main")
            git("config", "user.name", "test")
            git("config", "user.email", "test@example.com")
            git("config", "commit.gpgsign", "false")

            write(root, "srcs/a.cpp", f"// {NOLINT}\nint a = 0;\n")
            git("add", "srcs/a.cpp")
            git("commit", "-q", "-m", "base")

            git("checkout", "-q", "-b", "feature")
            write(root, "srcs/a.cpp", f"// {NOLINT}\nint a = 1;\n")
            git("add", "srcs/a.cpp")
            git("commit", "-q", "-m", "feature")

            git("checkout", "-q", "main")
            write(root, "srcs/a.cpp", f"// {NOLINT}\nint a = 2;\n")
            git("add", "srcs/a.cpp")
            git("commit", "-q", "-m", "main")

            git("checkout", "-q", "feature")
            rebase = git("rebase", "main", check=False)
            self.assertNotEqual(rebase.returncode, 0, "衝突状態が作れていません")

            # 前提確認: git ls-files は未 merge ファイルを stage ごとに重複して返す
            raw = [p for p in git("ls-files", "-z", "--", ".").stdout.split("\0") if p]
            self.assertGreater(raw.count("srcs/a.cpp"), 1)

            tracked = target.list_tracked_files(root)
            self.assertEqual(tracked, ["srcs/a.cpp"])
            counts = target.measure(root, tracked)
            self.assertEqual(counts["nolint"], 1)


class MainTest(unittest.TestCase):
    """一時 git repo を作って CLI を通しで実行する。"""

    def run_cli(self, root: Path, *args: str) -> subprocess.CompletedProcess:
        script = Path(target.__file__).resolve()
        code = (
            "import sys; sys.path.insert(0, %r); import check_lint_baseline as t; "
            "from pathlib import Path; t.USER_ENGINE_DIR = Path(%r); t.BASELINE_PATH = t.USER_ENGINE_DIR / 'lint-baseline.json'; "
            "sys.exit(t.main(['x', *%r]))" % (str(script.parent), str(root), list(args))
        )
        return subprocess.run(["python3", "-c", code], capture_output=True, text=True, check=False)

    def test_increase_fails_then_update_passes_and_decrease_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "-q"], cwd=root, check=True)
            sample_tree(root)
            target.write_baseline(
                {**dict.fromkeys(target.MEASURED_KEYS, 0), target.OPTIONAL_KEY: 7}, root / "lint-baseline.json"
            )
            subprocess.run(["git", "add", "."], cwd=root, check=True)

            # 基準値 0 より実測が多い: 失敗し、基準値の書き換えを案内する
            r = self.run_cli(root)
            self.assertEqual(r.returncode, 1, r.stderr)
            self.assertIn("lint-baseline.json", r.stderr)

            r = self.run_cli(root, "--warn-only")
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("抑制が増えています", r.stderr)

            # 同じ commit で基準値を実測に合わせれば通る。optional_access は保たれる
            self.assertEqual(self.run_cli(root, "--update").returncode, 0)
            self.assertEqual(target.load_baseline(root / "lint-baseline.json")[target.OPTIONAL_KEY], 7)
            self.assertEqual(self.run_cli(root).returncode, 0)

            # 抑制を1件消す: 通るが、基準値を下げるよう案内する
            write(root, "script/d.sh", "echo ok\n")
            r = self.run_cli(root)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("shellcheck_disable", r.stdout)

            # 基準値が壊れている (種類が不足): 失敗する
            (root / "lint-baseline.json").write_text(json.dumps({"counts": {"nolint": 0}}), encoding="utf-8")
            self.assertEqual(self.run_cli(root).returncode, 1)
            self.assertEqual(self.run_cli(root, "--warn-only").returncode, 1)


class StagedTest(unittest.TestCase):
    """--staged は、その commit が基準値を上げずに抑制を増やしたときだけ失敗にする。"""

    def git(self, root: Path, *args: str) -> None:
        env = {
            **os.environ,
            "GIT_AUTHOR_NAME": "t",
            "GIT_AUTHOR_EMAIL": "t@e",
            "GIT_COMMITTER_NAME": "t",
            "GIT_COMMITTER_EMAIL": "t@e",
        }
        subprocess.run(["git", *args], cwd=root, env=env, check=True, capture_output=True)

    def test_only_commits_that_add_suppressions_without_raising_baseline_fail(self):
        run = MainTest.run_cli
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.git(root, "init", "-q")
            sample_tree(root)
            base = root / "lint-baseline.json"
            target.write_baseline({**dict.fromkeys(target.MEASURED_KEYS, 0), target.OPTIONAL_KEY: 0}, base)
            self.git(root, "add", ".")
            self.assertEqual(run(self, root, "--update").returncode, 0)
            self.git(root, "add", ".")
            self.git(root, "commit", "-qm", "base")

            # 抑制に触れない commit は通る (全体が基準値を超えていても止めない)
            target.write_baseline({**dict.fromkeys(target.MEASURED_KEYS, 0), target.OPTIONAL_KEY: 0}, base)
            write(root, "docs/f.md", "別の内容\n")
            self.git(root, "add", ".")
            r = run(self, root, "--staged", "--warn-only")
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("抑制が増えています", r.stderr)
            self.git(root, "checkout", "-q", "--", "lint-baseline.json")
            self.git(root, "reset", "-q")
            self.git(root, "checkout", "-q", "--", ".")

            # 抑制を足し、基準値を上げない commit は失敗する
            write(root, "srcs/a.cpp", f"// {NOLINT}\n// {NOLINT}\nint a;\n// check-file-lines: ignore 理由\n")
            self.git(root, "add", ".")
            r = run(self, root, "--staged", "--warn-only")
            self.assertEqual(r.returncode, 1, r.stderr)
            self.assertIn("nolint", r.stderr)

            # 同じ commit で基準値を上げれば通る
            self.assertEqual(run(self, root, "--update").returncode, 0)
            self.git(root, "add", ".")
            r = run(self, root, "--staged", "--warn-only")
            self.assertEqual(r.returncode, 0, r.stderr)

            # 抑制を減らす commit は通る
            self.git(root, "commit", "-qm", "raise")
            write(root, "srcs/a.cpp", "int a;\n")
            self.git(root, "add", ".")
            self.assertEqual(run(self, root, "--staged", "--warn-only").returncode, 0)


if __name__ == "__main__":
    unittest.main()
