"""assets/brand/ の派生物(PNG・ICO)が正本の SVG から作り直されたままであることを確かめる。

icon.svg・icon_small.svg・banner.svg の SHA256 も manifest.json で見る。
変換の依存を足さないよう、描画はせず manifest.json の SHA256 と画像の大きさだけを見る。
失敗したら `uv run script/build_brand_assets.py` で作り直す。
"""

import hashlib
import json
import struct
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[5]
BRAND = REPO_ROOT / "assets/brand"
REBUILD = "uv run script/build_brand_assets.py で作り直す"


def png_size(path: Path) -> tuple[int, int]:
    data = path.read_bytes()[:24]
    if data[:8] != b"\x89PNG\r\n\x1a\n" or data[12:16] != b"IHDR":
        raise AssertionError(f"PNG ではない: {path.name}")
    return struct.unpack(">II", data[16:24])


def ico_sizes(path: Path) -> list[int]:
    data = path.read_bytes()
    reserved, kind, count = struct.unpack("<HHH", data[:6])
    if (reserved, kind) != (0, 1):
        raise AssertionError(f"ICO ではない: {path.name}")
    return sorted(data[6 + 16 * i] or 256 for i in range(count))


class BrandAssetsTest(unittest.TestCase):
    def test_outputs_match_sources(self):
        manifest = json.loads((BRAND / "manifest.json").read_text(encoding="utf-8"))["sha256"]
        self.assertIn("icon.svg", manifest)
        self.assertIn("icon_small.svg", manifest)
        self.assertIn("banner.svg", manifest)
        for name, digest in manifest.items():
            with self.subTest(name=name):
                actual = hashlib.sha256((BRAND / name).read_bytes()).hexdigest()
                self.assertEqual(actual, digest, f"{name} が manifest.json と違う。{REBUILD}")

    def test_output_sizes(self):
        self.assertEqual(png_size(BRAND / "banner-640x360.png"), (640, 360))
        self.assertEqual(png_size(BRAND / "social-preview.png"), (1280, 640))
        self.assertLess((BRAND / "social-preview.png").stat().st_size, 1_000_000)
        width, height = png_size(BRAND / "banner-readme.png")
        self.assertEqual(width, 1280)
        self.assertLess(height, width * 1080 // 1920)
        sizes = ico_sizes(BRAND / "icon.ico")
        self.assertEqual((sizes[0], sizes[-1]), (16, 256))


if __name__ == "__main__":
    unittest.main()
