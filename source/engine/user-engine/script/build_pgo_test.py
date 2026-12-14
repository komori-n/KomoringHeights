import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import build_pgo as target

SOURCE_DIR = Path(__file__).resolve().parents[3]


def make_dry_run(*args: str) -> subprocess.CompletedProcess[str]:
    """source/Makefile の PGO ブロックだけを確認するため、`make -n normal` の出力を返す（build はしない）。"""
    return subprocess.run(["make", "-n", "normal", *args], cwd=SOURCE_DIR, capture_output=True, text=True, check=False)


class PgoMakefileBlockTest(unittest.TestCase):
    def test_default_build_has_no_profile_flags(self):
        result = make_dry_run("COMPILER=clang++")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("-fprofile", result.stdout)

    def test_generate_adds_instrumentation_to_compile_and_link(self):
        result = make_dry_run("COMPILER=clang++", "PGO=generate")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("-fprofile-instr-generate", result.stdout)
        self.assertNotIn("-fprofile-instr-use", result.stdout)

    def test_use_passes_absolute_profile_path(self):
        result = make_dry_run("COMPILER=clang++", "PGO=use", "PGO_PROFILE=../pgo/kh.profdata")
        self.assertEqual(result.returncode, 0, result.stderr)
        expected = f"-fprofile-instr-use={(SOURCE_DIR / '../pgo/kh.profdata').resolve()}"
        self.assertIn(expected, result.stdout)

    def test_use_skips_the_normal_manifest_stamp(self):
        generate = make_dry_run("COMPILER=clang++", "PGO=generate")
        self.assertNotIn("build_artifact_manifest.py", generate.stdout)
        normal = make_dry_run("COMPILER=clang++")
        self.assertIn("build_artifact_manifest.py", normal.stdout)

    def test_em_plus_plus_is_accepted_for_wasm(self):
        result = make_dry_run("COMPILER=em++", "PGO=use", "PGO_PROFILE=x.profdata")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_invalid_settings_are_rejected(self):
        cases = {
            "use without profile": ("COMPILER=clang++", "PGO=use"),
            "gcc": ("COMPILER=g++", "PGO=generate"),
            "unknown mode": ("COMPILER=clang++", "PGO=bogus"),
        }
        for name, args in cases.items():
            with self.subTest(name):
                self.assertNotEqual(make_dry_run(*args).returncode, 0)


class FindProfdataTest(unittest.TestCase):
    def test_environment_variable_wins(self):
        with patch.dict(os.environ, {"LLVM_PROFDATA": "/opt/llvm/bin/llvm-profdata"}):
            self.assertEqual(target.find_profdata(["COMPILER=clang++-19"]), "/opt/llvm/bin/llvm-profdata")

    def test_versioned_compiler_selects_matching_profdata(self):
        env = {k: v for k, v in os.environ.items() if k != "LLVM_PROFDATA"}
        with (
            patch.dict(os.environ, env, clear=True),
            patch.object(target.shutil, "which", side_effect=lambda name: f"/usr/bin/{name}"),
        ):
            self.assertEqual(target.find_profdata(["TARGET_CPU=AVX2", "COMPILER=clang++-19"]), "llvm-profdata-19")


if __name__ == "__main__":
    unittest.main()


class PrepareUseDirTest(unittest.TestCase):
    def test_reuses_obj_for_same_profdata_and_clears_for_changed_profdata(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            use_dir = root / "use"
            profdata = root / "kh.profdata"
            profdata.write_bytes(b"a")

            target.prepare_use_dir(use_dir, profdata)
            obj = use_dir / "x.o"
            obj.write_text("obj")
            target.prepare_use_dir(use_dir, profdata)
            self.assertTrue(obj.exists())

            profdata.write_bytes(b"b")
            target.prepare_use_dir(use_dir, profdata)
            self.assertFalse(obj.exists())
            self.assertTrue((use_dir / target.PROFDATA_STAMP).is_file())

    def test_clears_use_dir_without_stamp(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            use_dir = root / "use"
            use_dir.mkdir()
            (use_dir / "old.o").write_text("obj")
            profdata = root / "kh.profdata"
            profdata.write_bytes(b"a")
            target.prepare_use_dir(use_dir, profdata)
            self.assertFalse((use_dir / "old.o").exists())
