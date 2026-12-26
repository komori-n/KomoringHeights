import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import check_static_init as checker
import normal_engine


class CheckStaticInitUnitTest(unittest.TestCase):
    def _compile(self, tmp: Path, name: str, code: str, extra_flags: list[str]) -> Path:
        compiler = shutil.which("clang++") or shutil.which("g++")
        if not compiler:
            self.skipTest("C++ compiler not found")
        src = tmp / f"{name}.cpp"
        obj = tmp / f"{name}.o"
        src.write_text(code, encoding="utf-8")
        subprocess.run(
            [compiler, "-std=c++17", "-O2", *extra_flags, "-c", str(src), "-o", str(obj)],
            check=True,
            capture_output=True,
            text=True,
        )
        return obj

    def test_detects_dynamic_global_ctor_and_allows_function_local_static(self):
        bad_code = """
#include <string>
std::string g_bad("dynamic_init_string_long_enough_to_avoid_sso");
"""
        attr_ctor_code = """
extern void side_effect();
__attribute__((constructor)) static void init_fn() { side_effect(); }
"""
        good_code = """
#include <string>
const std::string& Good() {
  static const std::string value("function_local_static_string_long_enough");
  return value;
}
constexpr int kConst = 42;
"""
        flag_sets = [[]]
        if shutil.which("clang++"):
            flag_sets.append(["-flto"])

        with tempfile.TemporaryDirectory() as folder:
            tmp = Path(folder)
            for idx, flags in enumerate(flag_sets):
                with self.subTest(flags=flags):
                    bad_obj = self._compile(tmp, f"bad_{idx}", bad_code, flags)
                    attr_obj = self._compile(tmp, f"attr_{idx}", attr_ctor_code, flags)
                    good_obj = self._compile(tmp, f"good_{idx}", good_code, flags)

                    self.assertTrue(checker.check_objects([bad_obj]))
                    self.assertTrue(checker.check_objects([attr_obj]))
                    self.assertEqual(checker.check_objects([good_obj]), [])


class UserEngineStaticInitTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if "KH_USI_ENGINE" in os.environ and not checker.DEFAULT_OBJ_DIR.is_dir():
            raise unittest.SkipTest("KH_USI_ENGINE 指定かつ obj/ が無いためスキップ")
        reason = normal_engine.problem()
        if reason is None:
            return
        if normal_engine.allow_missing():
            raise unittest.SkipTest(f"{normal_engine.ALLOW_ENV}=1: {reason}")
        raise AssertionError(reason)

    def test_user_engine_objects_have_no_dynamic_global_constructors(self):
        self.assertEqual(checker.check_dir(checker.DEFAULT_OBJ_DIR), [])


if __name__ == "__main__":
    unittest.main()
