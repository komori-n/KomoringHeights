# run_python_tests: split=2
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name("copy_worktree_build_artifacts.py")
MANIFEST_SCRIPT = Path(__file__).with_name("build_artifact_manifest.py")
ARTIFACTS = (
    Path("obj/main.o"),
    Path("obj/main.d"),
    Path("obj/.build-config"),
    Path("obj/.build-success"),
    Path("test_obj/source/engine/user-engine/tests/test.o"),
    Path("test_obj/source/engine/user-engine/tests/gtest.a"),
    Path("test_obj/source/engine/user-engine/tests/.build-config"),
    Path("test_obj/source/engine/user-engine/tests/.build-success"),
    Path("source/kh-usi-engine"),
    Path("source/engine/user-engine/kh-test"),
)


def run(*args: str | Path, cwd: Path, check: bool = True, hooks_env: bool = False) -> subprocess.CompletedProcess[str]:
    # 外部のgit設定(core.hooksPathなど)でhook検査の結果が変わらないよう、GIT_CONFIG_*を外す。
    env = {key: value for key, value in os.environ.items() if key != "CI" and not key.startswith("GIT_CONFIG_")}
    env["GIT_CONFIG_GLOBAL"] = os.devnull
    env["GIT_CONFIG_NOSYSTEM"] = "1"
    env.setdefault("GIT_AUTHOR_NAME", "Test User")
    env.setdefault("GIT_AUTHOR_EMAIL", "test@example.com")
    env.setdefault("GIT_COMMITTER_NAME", "Test User")
    env.setdefault("GIT_COMMITTER_EMAIL", "test@example.com")
    # コピーの検査にhook導入は無関係なので、既定ではCI扱いでhook検査を省く。
    if not hooks_env:
        env["CI"] = "1"
    return subprocess.run(
        [str(arg) for arg in args],
        cwd=cwd,
        env=env,
        check=check,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )


class CopyWorktreeBuildArtifactsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._template_dir = tempfile.TemporaryDirectory()
        root = Path(cls._template_dir.name).resolve() / "repository"
        root.mkdir()
        run("git", "init", "-q", cwd=root)
        (root / ".gitignore").write_text("obj/\ntest_obj/\nsource/kh-usi-engine\nsource/engine/user-engine/kh-test\n")
        for path in (
            Path("source/main.cpp"),
            Path("source/engine/user-engine/test.cpp"),
            Path("third-party/googletest/README"),
            Path("third-party/saturation_arithmetic/README"),
        ):
            (root / path).parent.mkdir(parents=True, exist_ok=True)
            (root / path).write_text(f"{path}\n")
        run("git", "add", ".", cwd=root)
        run("git", "commit", "-qm", "initial", cwd=root)
        for path in ARTIFACTS:
            source_path = root / path
            source_path.parent.mkdir(parents=True, exist_ok=True)
            source_path.write_text(f"artifact:{path}\n")
        for path in ARTIFACTS[-2:]:
            os.chmod(root / path, 0o755)
        for kind in ("normal", "test"):
            result = run(sys.executable, MANIFEST_SCRIPT, "--kind", kind, "--write", cwd=root)
            if result.returncode != 0:
                raise AssertionError(result.stderr)
        cls._template_root = root

    @classmethod
    def tearDownClass(cls) -> None:
        cls._template_dir.cleanup()

    def setUp(self) -> None:
        self.temporary_directory = tempfile.TemporaryDirectory()
        # macOSでは /var が /private/var へのsymlinkで、出力は実パスになる。
        self.root = Path(self.temporary_directory.name).resolve() / "repository"
        shutil.copytree(self._template_root, self.root)
        self.destination = Path(self.temporary_directory.name).resolve() / "destination"
        run("git", "worktree", "add", "-q", "--detach", self.destination, "HEAD", cwd=self.root)

    def tearDown(self) -> None:
        self.temporary_directory.cleanup()

    def copy(self, *, auto_source: bool = False) -> subprocess.CompletedProcess[str]:
        arguments: tuple[str | Path, ...]
        if auto_source:
            arguments = ("--auto-source",)
        else:
            arguments = (self.root, self.destination)
        return run(
            sys.executable,
            SCRIPT,
            *arguments,
            cwd=self.destination if auto_source else self.root,
            check=False,
        )

    def test_copies_independent_artifacts_without_changing_worktrees(self) -> None:
        source_input = self.destination / "source/main.cpp"
        future_time = time.time_ns() + 1_000_000_000
        os.utime(source_input, ns=(future_time, future_time))
        worktrees_before = run("git", "worktree", "list", "--porcelain", cwd=self.root).stdout
        result = self.copy()

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            run("git", "worktree", "list", "--porcelain", cwd=self.root).stdout,
            worktrees_before,
        )
        for path in ARTIFACTS:
            self.assertEqual((self.destination / path).read_bytes(), (self.root / path).read_bytes())
            self.assertNotEqual((self.destination / path).stat().st_ino, (self.root / path).stat().st_ino)

        config_mtime = (self.destination / "obj/.build-config").stat().st_mtime_ns
        object_mtime = (self.destination / "obj/main.o").stat().st_mtime_ns
        target_mtime = (self.destination / "source/kh-usi-engine").stat().st_mtime_ns
        self.assertLess(source_input.stat().st_mtime_ns, config_mtime)
        self.assertLess(config_mtime, object_mtime)
        self.assertLess(object_mtime, target_mtime)

        (self.destination / ARTIFACTS[0]).write_text("destination only\n")
        self.assertNotEqual(
            (self.destination / ARTIFACTS[0]).read_bytes(),
            (self.root / ARTIFACTS[0]).read_bytes(),
        )

    def test_rejects_changed_build_input(self) -> None:
        (self.destination / "source/main.cpp").write_text("changed\n")

        result = self.copy()

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("build入力に未コミット変更がある", result.stderr)
        self.assertFalse((self.destination / "obj").exists())

    def test_auto_source_copies_into_precreated_worktree(self) -> None:
        result = self.copy(auto_source=True)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"{self.root} -> {self.destination}", result.stdout)
        for path in ARTIFACTS:
            self.assertEqual((self.destination / path).read_bytes(), (self.root / path).read_bytes())

    def test_auto_source_skips_when_no_compatible_artifacts_exist(self) -> None:
        for path in (
            self.root / "obj",
            self.root / "test_obj",
            self.root / "source/kh-usi-engine",
            self.root / "source/engine/user-engine/kh-test",
        ):
            if path.is_dir():
                shutil.rmtree(path)
            else:
                path.unlink()

        result = self.copy(auto_source=True)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("コピーを省略した", result.stdout)
        self.assertFalse((self.destination / "obj").exists())

    def test_auto_source_skips_without_build_success_stamp(self) -> None:
        (self.root / "obj/.build-success").unlink()

        result = self.copy(auto_source=True)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("コピーを省略した", result.stdout)
        self.assertFalse((self.destination / "obj").exists())

    def test_auto_source_skips_when_successful_target_changes(self) -> None:
        (self.root / "source/kh-usi-engine").write_text("changed after build\n")

        result = self.copy(auto_source=True)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("コピーを省略した", result.stdout)
        self.assertFalse((self.destination / "obj").exists())

    def test_auto_source_skips_after_destination_build_started(self) -> None:
        destination_object = self.destination / "obj/main.o"
        destination_object.parent.mkdir(parents=True)
        destination_object.write_text("destination\n")

        result = self.copy(auto_source=True)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("コピーを省略した", result.stdout)
        self.assertEqual(destination_object.read_text(), "destination\n")

    def commit_in_destination(self, path: str, text: str) -> None:
        (self.destination / path).parent.mkdir(parents=True, exist_ok=True)
        (self.destination / path).write_text(text)
        run("git", "add", path, cwd=self.destination)
        run("git", "commit", "-qm", f"edit {path}", cwd=self.destination)

    def test_auto_source_copies_from_ancestor_and_marks_changed_inputs_stale(self) -> None:
        self.commit_in_destination("source/main.cpp", "changed\n")
        self.commit_in_destination("source/new.cpp", "new\n")

        result = self.copy(auto_source=True)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.destination / "source/kh-usi-engine").exists())
        self.assertFalse((self.destination / "source/engine/user-engine/kh-test").exists())
        self.assertIn("写していない", result.stdout)
        object_mtime = (self.destination / "obj/main.o").stat().st_mtime_ns
        for changed in ("source/main.cpp", "source/new.cpp"):
            self.assertGreater((self.destination / changed).stat().st_mtime_ns, object_mtime)
        unchanged = (self.destination / "source/engine/user-engine/test.cpp").stat().st_mtime_ns
        self.assertLess(unchanged, object_mtime)

    def assert_copied_binaries(self, *, engine: bool, kh_test: bool) -> None:
        result = self.copy(auto_source=True)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.destination / "obj/main.o").exists())
        self.assertEqual((self.destination / "source/kh-usi-engine").exists(), engine)
        self.assertEqual((self.destination / "source/engine/user-engine/kh-test").exists(), kh_test)

    def test_auto_source_keeps_binaries_when_only_uncompiled_files_change(self) -> None:
        self.commit_in_destination("source/engine/user-engine/script/probe.cpp", "probe\n")
        self.commit_in_destination("source/engine/user-engine/docs/note.md", "note\n")

        self.assert_copied_binaries(engine=True, kh_test=True)

    def test_auto_source_keeps_engine_when_only_tests_change(self) -> None:
        self.commit_in_destination("source/engine/user-engine/tests/new_test.cpp", "test\n")

        self.assert_copied_binaries(engine=True, kh_test=False)

    def test_auto_source_skips_engine_when_source_makefile_changes(self) -> None:
        self.commit_in_destination("source/Makefile", "flags\n")

        self.assert_copied_binaries(engine=False, kh_test=False)

    def test_auto_source_prefers_nearest_ancestor(self) -> None:
        self.commit_in_destination("source/main.cpp", "changed\n")
        near = self.destination.parent / "near"
        head = run("git", "rev-parse", "HEAD", cwd=self.destination).stdout.strip()
        run("git", "worktree", "add", "-q", "--detach", near, head, cwd=self.root)
        try:
            for path in ARTIFACTS:
                (near / path).parent.mkdir(parents=True, exist_ok=True)
                (near / path).write_text(f"near:{path}\n")
            for path in ARTIFACTS[-2:]:
                os.chmod(near / path, 0o755)
            for kind in ("normal", "test"):
                run(sys.executable, MANIFEST_SCRIPT, "--kind", kind, "--write", cwd=near)
            self.commit_in_destination("source/other.cpp", "other\n")

            result = self.copy(auto_source=True)

            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f"{near} -> {self.destination}", result.stdout)
        finally:
            run("git", "worktree", "remove", "--force", near, cwd=self.root, check=False)

    def test_auto_source_skips_diverged_head(self) -> None:
        self.commit_in_destination("source/main.cpp", "destination\n")
        (self.root / "README").write_text("root only\n")
        run("git", "add", "README", cwd=self.root)
        run("git", "commit", "-qm", "root", cwd=self.root)

        result = self.copy(auto_source=True)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("省略した", result.stdout)
        self.assertFalse((self.destination / "obj").exists())

    def advance_source_head_after_build(self) -> None:
        source_input = self.root / "source/main.cpp"
        source_input.write_text("advanced\n")
        future_time = time.time_ns() + 1_000_000_000
        os.utime(source_input, ns=(future_time, future_time))
        run("git", "commit", "-qam", "advance", cwd=self.root)
        head = run("git", "rev-parse", "HEAD", cwd=self.root).stdout.strip()
        run("git", "checkout", "-q", "--detach", head, cwd=self.destination)
        # buildせずにstampだけを現HEADへ書き直す。
        for kind in ("normal", "test"):
            run(sys.executable, MANIFEST_SCRIPT, "--kind", kind, "--write", cwd=self.root)

    def test_rejects_binary_built_before_source_head_advanced(self) -> None:
        self.advance_source_head_after_build()

        result = self.copy()

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("build入力より古い", result.stderr)
        self.assertFalse((self.destination / "obj").exists())

    def test_auto_source_skips_binary_built_before_source_head_advanced(self) -> None:
        self.advance_source_head_after_build()

        result = self.copy(auto_source=True)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("省略した", result.stdout)
        self.assertFalse((self.destination / "obj").exists())

    def test_auto_source_fails_when_hooks_are_not_installed(self) -> None:
        (self.root / ".pre-commit-config.yaml").write_text("repos: []\n")
        run("git", "add", ".", cwd=self.root)
        run("git", "commit", "-qm", "config", cwd=self.root)
        result = run(sys.executable, SCRIPT, "--auto-source", cwd=self.root, check=False, hooks_env=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("pre-commit install --hook-type pre-commit", result.stderr)

    def test_rejects_different_head(self) -> None:
        (self.root / "README").write_text("next commit\n")
        run("git", "add", "README", cwd=self.root)
        run("git", "commit", "-qm", "next", cwd=self.root)

        result = self.copy()

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("祖先ではない", result.stderr)
        self.assertFalse((self.destination / "obj").exists())


class UninitializedSubmoduleHintTest(unittest.TestCase):
    def test_skip_reports_uninitialized_build_submodules(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            repository = Path(directory) / "repository"
            repository.mkdir()
            run("git", "init", "-q", cwd=repository)
            run("git", "config", "user.email", "test@example.com", cwd=repository)
            run("git", "config", "user.name", "Test User", cwd=repository)
            (repository / "source").mkdir()
            (repository / "source/main.cpp").write_text("main\n")
            submodules = ("third-party/googletest", "third-party/saturation_arithmetic")
            (repository / ".gitmodules").write_text(
                "".join(
                    f'[submodule "{name}"]\n\tpath = {name}\n\turl = https://example.invalid/{name}.git\n'
                    for name in submodules
                )
            )
            run("git", "add", ".", cwd=repository)
            run("git", "commit", "-qm", "initial", cwd=repository)
            head = run("git", "rev-parse", "HEAD", cwd=repository).stdout.strip()
            for name in submodules:
                run("git", "update-index", "--add", "--cacheinfo", f"160000,{head},{name}", cwd=repository)
                (repository / name).mkdir(parents=True)
            run("git", "commit", "-qm", "add submodule", cwd=repository)

            result = run(sys.executable, SCRIPT, "--auto-source", cwd=repository)

        self.assertIn("コピーを省略した", result.stdout)
        self.assertIn(
            "git submodule update --init third-party/googletest third-party/saturation_arithmetic",
            result.stdout,
        )


if __name__ == "__main__":
    unittest.main()
