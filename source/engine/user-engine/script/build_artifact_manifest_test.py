import contextlib
import hashlib
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import build_artifact_manifest as target


@contextlib.contextmanager
def patched_git():
    """gitリポジトリを使わないテスト用に、HEADとsource/ tree hashを固定する。"""
    with (
        patch.object(target, "run_git", return_value="head"),
        patch.object(target, "working_tree_hash", return_value="tree"),
    ):
        yield


class NormalFixtureSeparationTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.normal = self.root / "source/kh-usi-engine"
        self.fixture = self.root / "obj/pv-fixture-provenance/engine"
        self.config = self.root / "obj/.build-config"
        for path in (self.normal, self.fixture, self.config):
            path.parent.mkdir(parents=True, exist_ok=True)
        self.normal.write_bytes(b"normal binary")
        self.fixture.write_bytes(b"fixture binary")
        self.config.write_bytes(b"normal config")

    def test_distinct_normal_binary_can_be_stamped_and_validated(self):
        with patched_git():
            target.write_manifest(self.root, "normal")
            target.validate_manifest(self.root, "normal")

    def test_legacy_fixture_copy_cannot_be_stamped_or_validated(self):
        with patched_git():
            target.write_manifest(self.root, "normal")
            self.normal.write_bytes(self.fixture.read_bytes())
            with self.assertRaisesRegex(target.ManifestError, "fixture"):
                target.validate_manifest(self.root, "normal")
            with self.assertRaisesRegex(target.ManifestError, "fixture"):
                target.write_manifest(self.root, "normal")

    def test_previous_fixture_hash_is_rejected_if_private_binary_changes(self):
        previous_hash = hashlib.sha256(self.fixture.read_bytes()).hexdigest()
        (self.fixture.parent / "last-build.json").write_text(json.dumps({"binary_sha256": previous_hash}))
        self.normal.write_bytes(self.fixture.read_bytes())
        self.fixture.write_bytes(b"new fixture binary")
        with self.assertRaisesRegex(target.ManifestError, "fixture"):
            target.write_manifest(self.root, "normal")

    def test_normal_build_without_fixture_remains_supported(self):
        self.fixture.unlink()
        with patched_git():
            target.write_manifest(self.root, "normal")
            target.validate_manifest(self.root, "normal")


class PgoFlagTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        for name, data in (
            ("source/kh-usi-engine", b"normal binary"),
            ("obj/.build-config", b"normal config"),
            ("source/kh-usi-engine-pgo", b"pgo binary"),
            ("obj/pgo/use/.build-config", b"pgo config"),
        ):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)

    def read_stamp(self, kind):
        return json.loads(target.manifest_path(self.root, kind).read_text(encoding="utf-8"))

    def test_pgo_flag_is_recorded_per_kind(self):
        with patched_git():
            target.write_manifest(self.root, "normal")
            target.write_manifest(self.root, "pgo")
            target.validate_manifest(self.root, "pgo")
        self.assertIs(self.read_stamp("normal")["pgo"], False)
        self.assertIs(self.read_stamp("pgo")["pgo"], True)

    def test_stamp_without_pgo_field_still_validates_as_non_pgo(self):
        with patched_git():
            target.write_manifest(self.root, "normal")
            stamp = target.manifest_path(self.root, "normal")
            legacy = self.read_stamp("normal")
            del legacy["pgo"]
            stamp.write_text(json.dumps(legacy), encoding="utf-8")
            target.validate_manifest(self.root, "normal")

    def test_pgo_stamp_claiming_non_pgo_is_rejected(self):
        with patched_git():
            target.write_manifest(self.root, "pgo")
            stamp = target.manifest_path(self.root, "pgo")
            wrong = self.read_stamp("pgo")
            wrong["pgo"] = False
            stamp.write_text(json.dumps(wrong), encoding="utf-8")
            with self.assertRaisesRegex(target.ManifestError, "pgo"):
                target.validate_manifest(self.root, "pgo")


def git(repo: Path, *args: str) -> str:
    return subprocess.run(
        ["git", "-C", str(repo), *args], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
    ).stdout.strip()


class GitRepositoryCase(unittest.TestCase):
    """build成果物を置いた一時gitリポジトリ（source/ をcommit済み）。"""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        git(self.root, "init", "-q")
        git(self.root, "config", "user.email", "test@example.com")
        git(self.root, "config", "user.name", "Test User")
        (self.root / ".gitignore").write_text(
            "obj/\ntest_obj/\nsource/kh-usi-engine\nsource/engine/user-engine/kh-test*\n"
        )
        (self.root / "source").mkdir()
        (self.root / "source/a.cpp").write_text("int a;\n")
        (self.root / "docs.md").write_text("outside source\n")
        git(self.root, "add", ".")
        git(self.root, "commit", "-qm", "initial")
        for name, data in (
            ("source/kh-usi-engine", b"normal binary"),
            ("obj/.build-config", b"normal config"),
            ("source/engine/user-engine/kh-test", b"test binary"),
            ("test_obj/source/engine/user-engine/tests/.build-config", b"test config"),
        ):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)

    def stamp(self, kind="test"):
        return json.loads(target.manifest_path(self.root, kind).read_text(encoding="utf-8"))


class WindowsExecutableTest(GitRepositoryCase):
    def test_normal_and_pgo_accept_exe_targets(self):
        (self.root / "source/kh-usi-engine").unlink()
        (self.root / "source/kh-usi-engine.exe").write_bytes(b"normal exe")
        (self.root / "obj/pgo/use").mkdir(parents=True)
        (self.root / "obj/pgo/use/.build-config").write_bytes(b"pgo config")
        (self.root / "source/kh-usi-engine-pgo.exe").write_bytes(b"pgo exe")
        for kind, data in (("normal", b"normal exe"), ("pgo", b"pgo exe")):
            target.write_manifest(self.root, kind)
            self.assertEqual(self.stamp(kind)["target_sha256"], hashlib.sha256(data).hexdigest())
            target.validate_manifest(self.root, kind)

    def test_missing_target_is_still_rejected(self):
        (self.root / "source/kh-usi-engine").unlink()
        with self.assertRaises(target.ManifestError):
            target.write_manifest(self.root, "normal")


class SourceTreeStampTest(GitRepositoryCase):
    """stampが作業ツリーのsource/ tree hashに結び付くことを確認する。"""

    def test_clean_tree_hash_equals_committed_source_tree(self):
        self.assertEqual(target.working_tree_hash(self.root), git(self.root, "rev-parse", "HEAD:source"))
        target.write_manifest(self.root, "test")
        self.assertEqual(self.stamp()["source_tree"], git(self.root, "rev-parse", "HEAD:source"))
        target.validate_manifest(self.root, "test")

    def test_uncommitted_edit_changes_hash_and_invalidates_stamp_with_same_head(self):
        target.write_manifest(self.root, "test")
        head = git(self.root, "rev-parse", "HEAD")
        (self.root / "source/a.cpp").write_text("int a = 1;\n")
        self.assertEqual(git(self.root, "rev-parse", "HEAD"), head)
        self.assertNotEqual(target.working_tree_hash(self.root), git(self.root, "rev-parse", "HEAD:source"))
        with self.assertRaisesRegex(target.ManifestError, "source/"):
            target.validate_manifest(self.root, "test")

    def test_stamp_written_from_dirty_tree_records_dirty_hash_and_fails_after_commit(self):
        (self.root / "source/a.cpp").write_text("int a = 1;\n")
        target.write_manifest(self.root, "test")
        dirty_hash = self.stamp()["source_tree"]
        self.assertNotEqual(dirty_hash, git(self.root, "rev-parse", "HEAD:source"))
        target.validate_manifest(self.root, "test")
        git(self.root, "commit", "-qam", "edit")
        # コミット後はHEADが進むため、HEAD一致では通らない。tree hashは同じ内容なので変わらない。
        self.assertEqual(target.working_tree_hash(self.root), dirty_hash)
        with self.assertRaisesRegex(target.ManifestError, "head"):
            target.validate_manifest(self.root, "test")

    def test_untracked_file_under_source_changes_hash_but_ignored_and_outside_do_not(self):
        clean = target.working_tree_hash(self.root)
        (self.root / "docs.md").write_text("changed outside source\n")
        (self.root / "source/kh-usi-engine").write_bytes(b"rebuilt")
        self.assertEqual(target.working_tree_hash(self.root), clean)
        (self.root / "source/new.cpp").write_text("int b;\n")
        self.assertNotEqual(target.working_tree_hash(self.root), clean)

    def test_hash_calculation_leaves_real_index_and_worktree_untouched(self):
        (self.root / "source/a.cpp").write_text("int a = 2;\n")
        before = git(self.root, "status", "--porcelain")
        target.working_tree_hash(self.root)
        self.assertEqual(git(self.root, "status", "--porcelain"), before)
        self.assertEqual(git(self.root, "diff", "--cached", "--name-only"), "")

    def test_tree_hash_works_with_read_only_objects_and_writes_nothing_there(self):
        (self.root / "source" / "new.txt").write_text("brand new content\n")
        expected = target.working_tree_hash(self.root)
        objects = self.root / ".git" / "objects"
        before = sorted(p.name for p in objects.rglob("*"))
        modes = [(p, p.stat().st_mode) for p in [objects, *objects.rglob("*")]]
        for path, mode in modes:
            path.chmod(mode & ~0o222)
        try:
            self.assertEqual(target.working_tree_hash(self.root), expected)
        finally:
            for path, mode in reversed(modes):
                path.chmod(mode)
        self.assertEqual(sorted(p.name for p in objects.rglob("*")), before)

    def test_dirty_tree_hash_equals_legacy_temp_index_hash(self):
        (self.root / "source" / "a.cpp").write_text("int a = 1;\n")
        (self.root / "source" / "new.txt").write_text("brand new content\n")
        env = {**os.environ, "GIT_INDEX_FILE": str(self.root / ".git" / "legacy-index")}
        for args in (["read-tree", "HEAD"], ["add", "-A", "--", "source"]):
            subprocess.run(["git", *args], cwd=self.root, env=env, check=True, capture_output=True)
        tree = subprocess.run(
            ["git", "write-tree"], cwd=self.root, env=env, check=True, capture_output=True, text=True
        ).stdout.strip()
        subtree = subprocess.run(
            ["git", "rev-parse", f"{tree}:source"], cwd=self.root, check=True, capture_output=True, text=True
        ).stdout.strip()
        self.assertEqual(target.working_tree_hash(self.root), subtree)

    def test_stamp_without_source_tree_is_rejected(self):
        target.write_manifest(self.root, "test")
        legacy = self.stamp()
        del legacy["source_tree"]
        target.manifest_path(self.root, "test").write_text(json.dumps(legacy), encoding="utf-8")
        with self.assertRaisesRegex(target.ManifestError, "旧形式"):
            target.validate_manifest(self.root, "test")

    def test_stamp_with_other_tree_hash_is_rejected(self):
        target.write_manifest(self.root, "test")
        wrong = self.stamp()
        wrong["source_tree"] = "0" * 40
        target.manifest_path(self.root, "test").write_text(json.dumps(wrong), encoding="utf-8")
        with self.assertRaisesRegex(target.ManifestError, "source/"):
            target.validate_manifest(self.root, "test")


class CheckStampKindsTest(GitRepositoryCase):
    def setUp(self):
        super().setUp()
        for name, data in (
            ("source/engine/user-engine/kh-test-tsan", b"tsan binary"),
            ("test_obj/sanitize-thread/source/engine/user-engine/tests/.build-config", b"tsan config"),
        ):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        os.utime(self.root / "source/kh-usi-engine", (4_000_000_000, 4_000_000_000))

    def test_every_check_kind_writes_a_same_shaped_stamp_in_its_own_file(self):
        stamps = set()
        with patch.dict(os.environ):
            os.environ.pop("KH_ALLOW_NO_ENGINE", None)
            os.environ.pop("KH_USI_ENGINE", None)
            for kind in ("test", "slow", "pv-regressions", "tsan"):
                stamp = target.write_manifest(self.root, kind)
                stamps.add(stamp)
                target.validate_manifest(self.root, kind)
                written = self.stamp(kind)
                self.assertEqual(written["kind"], kind)
                self.assertEqual(written["source_tree"], git(self.root, "rev-parse", "HEAD:source"))
                self.assertEqual(written["skipped_checks"], [])
        self.assertEqual(len(stamps), 4)

    def test_env_that_skips_checks_is_recorded_in_the_stamp(self):
        with patch.dict(os.environ, {"KH_ALLOW_NO_ENGINE": "1", "KH_USI_ENGINE": "/x/engine"}):
            target.write_manifest(self.root, "test")
            target.write_manifest(self.root, "tsan")
            target.write_manifest(self.root, "slow")
        self.assertEqual(self.stamp("test")["skipped_checks"], ["KH_ALLOW_NO_ENGINE", "KH_USI_ENGINE"])
        self.assertEqual(self.stamp("tsan")["skipped_checks"], ["KH_ALLOW_NO_ENGINE", "KH_USI_ENGINE"])
        self.assertEqual(self.stamp("slow")["skipped_checks"], ["KH_ALLOW_NO_ENGINE", "KH_USI_ENGINE"])

    def test_allow_no_engine_other_than_one_is_not_a_skip(self):
        with patch.dict(os.environ, {"KH_ALLOW_NO_ENGINE": "0"}, clear=False):
            os.environ.pop("KH_USI_ENGINE", None)
            target.write_manifest(self.root, "test")
        self.assertEqual(self.stamp("test")["skipped_checks"], [])

    def test_pv_regressions_stamp_refuses_engine_older_than_sources(self):
        os.utime(self.root / "source/kh-usi-engine", (1_000_000_000, 1_000_000_000))
        with self.assertRaisesRegex(target.ManifestError, "古い"):
            target.write_manifest(self.root, "pv-regressions")
        self.assertFalse(target.manifest_path(self.root, "pv-regressions").exists())

    def test_normal_stamp_has_no_skipped_checks_field(self):
        target.write_manifest(self.root, "normal")
        self.assertNotIn("skipped_checks", self.stamp("normal"))


class OutsideGitTest(unittest.TestCase):
    def test_write_outside_git_succeeds_without_stamp(self):
        with tempfile.TemporaryDirectory() as directory:
            for kind in ("normal", "pgo"):
                result = subprocess.run(
                    ["python3", str(Path(target.__file__).resolve()), "--kind", kind, "--write"],
                    cwd=directory,
                    env={**os.environ, "GIT_CEILING_DIRECTORIES": str(Path(directory).parent)},
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(list(Path(directory).iterdir()), [])

    def test_validate_outside_git_still_fails(self):
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run(
                ["python3", str(Path(target.__file__).resolve()), "--kind", "normal", "--validate"],
                cwd=directory,
                env={**os.environ, "GIT_CEILING_DIRECTORIES": str(Path(directory).parent)},
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(result.returncode, 0)


if __name__ == "__main__":
    unittest.main()
