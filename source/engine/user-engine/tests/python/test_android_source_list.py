"""jni/Android.mk のUSER_ENGINEソース一覧が source/Makefile と一致することを確認する。

ndk-buildはリンクまで走らせないと欠落に気づけないため、一覧の食い違いだけを静的に検査する。
"""

import re
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[5]
USER_SRCS = "engine/user-engine/srcs/"


def user_engine_sources(path, block_start):
    text = path.read_text(encoding="utf-8")
    start = text.index(block_start)
    end = text.index("\nendif", start)
    return set(re.findall(r"(?:\.\./source/)?(" + re.escape(USER_SRCS) + r"\S+?\.cpp)", text[start:end]))


class AndroidSourceListTest(unittest.TestCase):
    def test_user_engine_sources_match_makefile(self):
        make = user_engine_sources(REPO_ROOT / "source" / "Makefile", "SOURCES += \\\n               " + USER_SRCS)
        android = user_engine_sources(
            REPO_ROOT / "jni" / "Android.mk", "LOCAL_SRC_FILES += \\\n                ../source/" + USER_SRCS
        )
        self.assertGreater(len(make), 20)
        self.assertEqual(sorted(make - android), [], "Android.mkに無い")
        self.assertEqual(sorted(android - make), [], "source/Makefileに無い")


if __name__ == "__main__":
    unittest.main()
