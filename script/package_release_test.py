#!/usr/bin/env python3
import tempfile
import unittest
import zipfile
from pathlib import Path

import package_release


def make_artifacts(root: Path, names: list[str]) -> Path:
    artifacts = root / "artifacts"
    artifacts.mkdir()
    for name in names:
        (artifacts / name).write_bytes(b"dummy")
    return artifacts


class PackageReleaseTest(unittest.TestCase):
    def test_packages_one_zip_per_binary(self):
        names = [
            "KomoringHeights-windows-AVX2.exe",
            "KomoringHeights-windows-AVX2_ja.txt",
            "KomoringHeights-android-arm64-v8a",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            artifacts = make_artifacts(root, names)
            with zipfile.ZipFile(artifacts / package_release.WASM_ARCHIVE, "w") as wasm:
                wasm.writestr("kh.js", "dummy")
            archives = package_release.package(artifacts, root / "dist", "2.0.0-rc.1")
            contents = {path.name: zipfile.ZipFile(path).namelist() for path in archives}
            mode = zipfile.ZipFile(root / "dist/KomoringHeights-2.0.0-rc.1-windows-AVX2.zip").infolist()[0]
        self.assertEqual(
            contents,
            {
                "KomoringHeights-2.0.0-rc.1-wasm.zip": ["kh.js", "Copying.txt"],
                "KomoringHeights-2.0.0-rc.1-android-arm64-v8a.zip": [names[2], "Copying.txt"],
                "KomoringHeights-2.0.0-rc.1-windows-AVX2.zip": [names[0], names[1], "Copying.txt"],
            },
        )
        self.assertEqual(mode.external_attr >> 16, 0o100755)

    def test_rejects_missing_translation_and_unknown_file(self):
        for names in (["KomoringHeights-linux-AVX2"], ["user-linux-AVX2"]):
            with self.subTest(names=names), tempfile.TemporaryDirectory() as tmp:
                artifacts = make_artifacts(Path(tmp), names)
                with self.assertRaises(package_release.PackageError):
                    package_release.package(artifacts, Path(tmp) / "dist", "2.0.0")

    def test_body_appends_filled_guide_to_note(self):
        body = package_release.build_body("kh-v2.0.0-rc.1", "owner/repo")
        self.assertIn("KomoringHeights-2.0.0-rc.1-windows-AVX2.zip", body)
        self.assertIn("https://github.com/owner/repo/tree/kh-v2.0.0-rc.1", body)
        self.assertNotIn("{", body)


if __name__ == "__main__":
    unittest.main()
