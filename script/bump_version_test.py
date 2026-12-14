#!/usr/bin/env python3
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import bump_version

SCRIPT = Path(__file__).resolve().with_name("bump_version.py")
CONFIG = b'\xef\xbb\xbf#ifndef X\n#define ENGINE_VERSION "1.1.1"\n#endif\n'
# hook 内から実行しても一時 repo だけを操作するよう、GIT_* と利用者の設定を外す。
ENV = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")} | {
    "GIT_CONFIG_GLOBAL": os.devnull,
    "GIT_CONFIG_NOSYSTEM": "1",
}


class BumpVersionTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.config = self.root / "source/config.h"
        self.config.parent.mkdir()
        self.config.write_bytes(CONFIG)
        self.git("init", "-q")
        self.git("config", "user.name", "test")
        self.git("config", "user.email", "test@example.com")
        self.git("add", ".")
        self.git("commit", "-q", "-m", "init")

    def git(self, *args):
        return subprocess.run(["git", *args], cwd=self.root, env=ENV, check=True, capture_output=True, text=True).stdout

    def run_script(self, *args):
        return subprocess.run(
            [sys.executable, str(SCRIPT), *args], cwd=self.root, env=ENV, capture_output=True, text=True
        )

    def snapshot(self):
        return (
            self.git("rev-parse", "HEAD"),
            self.git("status", "--porcelain"),
            self.git("tag", "--list"),
            self.config.read_bytes(),
        )

    def assert_fails_without_change(self, *args):
        before = self.snapshot()
        result = self.run_script(*args)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("error:", result.stderr)
        self.assertEqual(self.snapshot(), before)

    def test_bump_commits_and_tags(self):
        for version in ("2.0.0-rc.1", "2.0.0"):
            with self.subTest(version=version):
                result = self.run_script(version)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(self.config.read_bytes(), CONFIG.replace(b"1.1.1", version.encode()))
                self.assertEqual(self.git("log", "-1", "--format=%s").strip(), f"chore: bump version ({version})")
                self.assertEqual(self.git("cat-file", "-t", f"dev-v{version}").strip(), "tag")
                self.assertEqual(self.git("rev-parse", f"dev-v{version}^{{}}"), self.git("rev-parse", "HEAD"))
                self.assertEqual(self.git("status", "--porcelain"), "")
                self.assertEqual(self.run_script("--check-tag", f"kh-v{version}").returncode, 0)

    def test_dry_run_changes_nothing(self):
        before = self.snapshot()
        result = self.run_script("2.0.0-rc.1", "--dry-run")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("dev-v2.0.0-rc.1", result.stdout)
        self.assertEqual(self.snapshot(), before)

    def test_invalid_version(self):
        for version in ("2.0.0-rc1", "2.0.0-rc.0", "2.0.0-beta.1", "2.0", "v2.0.0", "02.0.0", "2.0.0\n", ""):
            with self.subTest(version=version):
                self.assert_fails_without_change(version)

    def test_same_version(self):
        self.assert_fails_without_change("1.1.1")

    def test_existing_tag(self):
        self.git("tag", "dev-v2.0.0")
        self.assert_fails_without_change("2.0.0")
        self.assert_fails_without_change("2.0.0", "--dry-run")

    def test_modified_tree(self):
        self.config.write_bytes(CONFIG + b"// edit\n")
        self.assert_fails_without_change("2.0.0")

    def test_staged_change(self):
        (self.root / "staged").write_text("x")
        self.git("add", "staged")
        self.assert_fails_without_change("2.0.0")

    def test_untracked_file(self):
        (self.root / "untracked").write_text("x")
        self.assert_fails_without_change("2.0.0")

    def test_rejected_commit_restores_config(self):
        hook = self.root / ".git/hooks/pre-commit"
        hook.parent.mkdir(exist_ok=True)
        hook.write_text("#!/bin/sh\nexit 1\n")
        hook.chmod(0o755)
        self.assert_fails_without_change("2.0.0")

    def test_failed_tag_removes_commit(self):
        # 同名で始まる ref があると、一覧には出ないがタグの作成は失敗する。
        self.git("tag", "dev-v2.0.0/child")
        self.assert_fails_without_change("2.0.0")

    def test_check_tag_rejects_mismatch(self):
        for tag in ("kh-v2.0.0", "kh-v1.1.1-rc.1", "v1.1.1", "kh-V1.1.1"):
            with self.subTest(tag=tag):
                self.assert_fails_without_change("--check-tag", tag)

    def test_check_tag_rejects_invalid_version_even_if_equal(self):
        with self.assertRaises(bump_version.BumpError):
            bump_version.check_tag("kh-v2.0.0-rc1", b'#define ENGINE_VERSION "2.0.0-rc1"\n')

    def test_repository_config_is_readable(self):
        bump_version.read_engine_version((SCRIPT.parents[1] / "source/config.h").read_bytes())


if __name__ == "__main__":
    unittest.main()
