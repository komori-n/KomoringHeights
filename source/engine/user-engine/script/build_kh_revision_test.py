import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import build_artifact_manifest as manifest
import build_kh_revision as target


def git(cwd: Path, *args: str) -> str:
    proc = subprocess.run(
        ["git", "-c", "user.name=t", "-c", "user.email=t@example.com", "-c", "protocol.file.allow=always", *args],
        cwd=cwd,
        text=True,
        capture_output=True,
        check=True,
    )
    return proc.stdout.strip()


def make_sub_repo(root: Path) -> tuple[Path, str]:
    sub = root / "subsrc"
    sub.mkdir()
    git(sub, "init", "-q")
    (sub / "a.txt").write_text("hello\n")
    git(sub, "add", "a.txt")
    git(sub, "commit", "-q", "-m", "init")
    return sub, git(sub, "rev-parse", "HEAD")


class ExtractSubmodulesTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        self.sub_src, self.sub_commit = make_sub_repo(self.root)
        self.repo = self.root / "repo"
        self.repo.mkdir()
        git(self.repo, "init", "-q")
        git(self.repo, "submodule", "add", "-q", str(self.sub_src), "third-party/sub")
        git(self.repo, "commit", "-q", "-m", "add sub")
        self.commit = git(self.repo, "rev-parse", "HEAD")
        self.worktree_out = self.root / "out"
        self.worktree_out.mkdir()

    def extract(self):
        with patch.object(target, "REPO_ROOT", self.repo):
            return target.extract_submodules(self.commit, self.worktree_out)

    def test_initialized_submodule(self):
        result = self.extract()
        self.assertEqual(result, [{"path": "third-party/sub", "commit": self.sub_commit}])
        self.assertEqual((self.worktree_out / "third-party/sub/a.txt").read_text(), "hello\n")

    def test_uninitialized_uses_common_dir_modules(self):
        # 初期化済み submodule を空ディレクトリに戻し、modules/ だけ残す(submodule を初期化していない worktree 相当)
        sub_dir = self.repo / "third-party/sub"
        for child in list(sub_dir.iterdir()):
            if child.is_dir():
                subprocess.run(["rm", "-rf", str(child)], check=True)
            else:
                child.unlink()
        self.assertTrue((self.repo / ".git/modules/third-party/sub").is_dir())
        result = self.extract()
        self.assertEqual(result, [{"path": "third-party/sub", "commit": self.sub_commit}])
        self.assertEqual((self.worktree_out / "third-party/sub/a.txt").read_text(), "hello\n")

    def test_missing_everywhere_reports_path_and_commit(self):
        sub_dir = self.repo / "third-party/sub"
        subprocess.run(["rm", "-rf", str(sub_dir), str(self.repo / ".git/modules")], check=True)
        sub_dir.mkdir()
        with self.assertRaises(RuntimeError) as ctx:
            self.extract()
        message = str(ctx.exception)
        self.assertIn("third-party/sub", message)
        self.assertIn(self.sub_commit, message)


class InitExportRepoTest(unittest.TestCase):
    """git 管理外の export 先でも build_artifact_manifest.py の git 呼び出しが通る。"""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        self.repo = self.root / "repo"
        self.repo.mkdir()
        git(self.repo, "init", "-q")
        (self.repo / "source/engine/user-engine").mkdir(parents=True)
        (self.repo / "source/engine/user-engine/a.cpp").write_text("int a;\n")
        (self.repo / ".gitignore").write_text("*.o\n")
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "init")
        self.commit = git(self.repo, "rev-parse", "HEAD")
        self.export = self.root / "export"
        self.export.mkdir()
        archive = subprocess.run(
            ["git", "archive", "--format=tar", self.commit], cwd=self.repo, stdout=subprocess.PIPE, check=True
        )
        subprocess.run(["tar", "-x", "-C", str(self.export)], input=archive.stdout, check=True)

    def test_export_is_not_a_git_repo_before_init(self):
        proc = subprocess.run(["git", "-C", str(self.export), "rev-parse", "HEAD"], capture_output=True)
        self.assertNotEqual(proc.returncode, 0)

    def test_manifest_git_calls_work_after_init(self):
        target.init_export_repo(self.export, self.commit)
        self.assertEqual(
            manifest.committed_tree_hash(self.export, "HEAD", "source"),
            manifest.working_tree_hash(self.export, "source"),
        )
        # 元の repo の HEAD は変わらない
        self.assertEqual(git(self.repo, "rev-parse", "HEAD"), self.commit)

    def test_manifest_script_runs_in_export(self):
        target.init_export_repo(self.export, self.commit)
        self.assertTrue(manifest.run_git(self.export, "rev-parse", "HEAD"))


if __name__ == "__main__":
    unittest.main()
