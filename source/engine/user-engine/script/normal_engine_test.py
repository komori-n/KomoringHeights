import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import normal_engine


def make_repo(folder: Path) -> Path:
    subprocess.run(["git", "init", "-q", str(folder)], check=True)
    names = (
        "source/a.cpp",
        "source/Makefile",
        "source/engine/user-engine/Makefile",
        "source/engine/user-engine/tests/t.cpp",
        "source/engine/user-engine/script/x.py",
        "source/engine/user-engine/wasm/adapter.cpp",
    )
    for name in names:
        path = folder / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("x")
        os.utime(path, (1, 1))
    subprocess.run(["git", "-C", str(folder), "add", "."], check=True)
    return folder


def touch(path: Path, mtime: float) -> None:
    os.utime(path, (mtime, mtime))


class NormalEngineTest(unittest.TestCase):
    def setUp(self):
        patcher = mock.patch.dict(os.environ)
        patcher.start()
        self.addCleanup(patcher.stop)
        os.environ.pop("KH_USI_ENGINE", None)
        # CI は KH_ALLOW_NO_ENGINE=1 で走るため、外すと build の失敗を見るテストが build まで進まない。
        os.environ.pop(normal_engine.ALLOW_ENV, None)

    def test_missing_engine_is_a_problem(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = make_repo(Path(folder))
            self.assertIn("通常engineがない", normal_engine.problem(repo))

    def test_engine_older_than_a_source_is_stale(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = make_repo(Path(folder))
            engine = repo / "source/kh-usi-engine"
            engine.write_text("bin")
            touch(engine, 1000)
            touch(repo / "source/a.cpp", 2000)
            self.assertIn("source/a.cpp", normal_engine.problem(repo))
            touch(engine, 3000)
            self.assertIsNone(normal_engine.problem(repo))

    def test_files_that_do_not_affect_the_engine_are_ignored(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = make_repo(Path(folder))
            engine = repo / "source/kh-usi-engine"
            engine.write_text("bin")
            touch(engine, 1000)
            touch(repo / "source/a.cpp", 500)
            touch(repo / "source/engine/user-engine/tests/t.cpp", 2000)
            touch(repo / "source/engine/user-engine/script/x.py", 2000)
            self.assertIsNone(normal_engine.problem(repo))
            touch(repo / "source/engine/user-engine/wasm/adapter.cpp", 2000)

    def test_only_the_normal_build_makefile_makes_the_engine_stale(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = make_repo(Path(folder))
            engine = repo / "source/kh-usi-engine"
            engine.write_text("bin")
            touch(engine, 1000)
            touch(repo / "source/a.cpp", 500)
            touch(repo / "source/Makefile", 500)
            touch(repo / "source/engine/user-engine/Makefile", 2000)
            self.assertIsNone(normal_engine.problem(repo))
            touch(repo / "source/Makefile", 3000)
            self.assertIn("source/Makefile", normal_engine.problem(repo))

    def test_only_dependencies_of_the_normal_build_make_the_engine_stale(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = make_repo(Path(folder))
            for name in ("source/used.hpp", "source/unused.hpp"):
                (repo / name).write_text("x")
                touch(repo / name, 500)
            subprocess.run(["git", "-C", str(repo), "add", "."], check=True)
            engine = repo / "source/kh-usi-engine"
            engine.write_text("bin")
            touch(engine, 1000)
            # .d が無いうちは依存が分からないので、すべてのソースを見る
            touch(repo / "source/unused.hpp", 2000)
            self.assertIn("source/unused.hpp", normal_engine.problem(repo))

            (repo / "obj/pgo").mkdir(parents=True)
            (repo / "obj/main.d").write_text("")
            (repo / "obj/a.d").write_text("../obj/a.o: a.cpp \\\n  used.hpp\nused.hpp:\n")
            (repo / "obj/pgo/a.d").write_text("../obj/pgo/a.o: a.cpp unused.hpp\n")
            self.assertIsNone(normal_engine.problem(repo))
            touch(repo / "source/used.hpp", 2000)
            self.assertIn("source/used.hpp", normal_engine.problem(repo))

    def test_explicit_engine_skips_staleness_check(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = make_repo(Path(folder))
            engine = Path(folder) / "custom-engine"
            engine.write_text("bin")
            touch(engine, 1000)
            touch(repo / "source/a.cpp", 2000)
            os.environ["KH_USI_ENGINE"] = str(engine)
            self.assertIsNone(normal_engine.problem(repo))

    def test_ensure_built_rebuilds_only_a_stale_or_missing_engine(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = make_repo(Path(folder))
            engine = repo / "source/kh-usi-engine"
            engine = repo / "source/kh-usi-engine"
            with mock.patch.object(normal_engine, "build_normal") as build:
                build.side_effect = lambda r: (touch(engine, 5000), subprocess.CompletedProcess([], 0, "", ""))[1]
                # 新しいengineなら build しない
                engine.write_text("bin")
                touch(engine, 3000)
                self.assertIsNone(normal_engine.ensure_built(repo))
                build.assert_not_called()
                # 古いengineは build し直し、build後に古くない判定になる
                touch(repo / "source/a.cpp", 4000)
                self.assertIsNone(normal_engine.ensure_built(repo))
                build.assert_called_once_with(repo)

    def test_ensure_built_reports_failed_build(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = make_repo(Path(folder))
            with mock.patch.object(normal_engine, "build_normal") as build:
                build.return_value = subprocess.CompletedProcess([], 2, "", "error: boom")
                self.assertIn("build に失敗", normal_engine.ensure_built(repo))

    def test_ensure_built_does_not_build_for_external_or_allowed_engine(self):
        with tempfile.TemporaryDirectory() as folder:
            repo = make_repo(Path(folder))
            with mock.patch.object(normal_engine, "build_normal") as build:
                os.environ["KH_USI_ENGINE"] = str(Path(folder) / "missing-engine")
                self.assertIn("通常engineがない", normal_engine.ensure_built(repo))
                del os.environ["KH_USI_ENGINE"]
                os.environ[normal_engine.ALLOW_ENV] = "1"
                self.assertIn("通常engineがない", normal_engine.ensure_built(repo))
                build.assert_not_called()

    def test_allow_flag_only_with_exact_one(self):
        os.environ[normal_engine.ALLOW_ENV] = "1"
        self.assertTrue(normal_engine.allow_missing())
        os.environ[normal_engine.ALLOW_ENV] = "true"
        self.assertFalse(normal_engine.allow_missing())


if __name__ == "__main__":
    unittest.main()
