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
    def package(self, with_brand: bool) -> tuple[list[str], dict[str, list[str]], int, dict[str, bytes]]:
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
            archives = package_release.package(artifacts, root / "dist", "2.0.0-rc.1", with_brand)
            contents = {path.name: zipfile.ZipFile(path).namelist() for path in archives}
            mode = zipfile.ZipFile(root / "dist/KomoringHeights-2.0.0-rc.1-windows-AVX2.zip").infolist()[0]
            brand = {}
            if with_brand:
                wasm_zip = zipfile.ZipFile(root / "dist/KomoringHeights-2.0.0-rc.1-wasm.zip")
                brand = {name: wasm_zip.read(name) for name in package_release.BRAND_ENTRIES}
        return names, contents, mode.external_attr >> 16, brand

    def test_packages_one_zip_per_binary_without_brand(self):
        names, contents, mode, _ = self.package(with_brand=False)
        self.assertEqual(
            contents,
            {
                "KomoringHeights-2.0.0-rc.1-wasm.zip": ["kh.js", "Copying.txt"],
                "KomoringHeights-2.0.0-rc.1-android-arm64-v8a.zip": [names[2], "Copying.txt"],
                "KomoringHeights-2.0.0-rc.1-windows-AVX2.zip": [names[0], names[1], "Copying.txt"],
            },
        )
        self.assertEqual(mode, 0o100755)

    def test_with_brand_adds_logos_to_every_zip(self):
        names, contents, mode, brand = self.package(with_brand=True)
        logos = ["banner.png", "KomoringHeights.ico", "LICENSE-brand.txt"]
        self.assertEqual(
            contents,
            {
                "KomoringHeights-2.0.0-rc.1-wasm.zip": ["kh.js", "Copying.txt", *logos],
                "KomoringHeights-2.0.0-rc.1-android-arm64-v8a.zip": [names[2], "Copying.txt", *logos],
                "KomoringHeights-2.0.0-rc.1-windows-AVX2.zip": [names[0], names[1], "Copying.txt", *logos],
            },
        )
        self.assertEqual(mode, 0o100755)
        for name, path in package_release.BRAND_ENTRIES.items():
            self.assertEqual(brand[name], path.read_bytes(), name)

    def test_rejects_missing_translation_and_unknown_file(self):
        unsigned = ["KomoringHeights-android-arm64-v8a", "KomoringHeights-2.0.0-shogidroid2-unsigned.apk"]
        for names in (["KomoringHeights-linux-AVX2"], ["user-linux-AVX2"], unsigned):
            with self.subTest(names=names), tempfile.TemporaryDirectory() as tmp:
                artifacts = make_artifacts(Path(tmp), names)
                with self.assertRaises(package_release.PackageError):
                    package_release.package(artifacts, Path(tmp) / "dist", "2.0.0")

    def test_body_appends_filled_guide_to_note(self):
        body = package_release.build_body("kh-v2.0.0-rc.1", "owner/repo")
        self.assertIn("KomoringHeights-2.0.0-rc.1-windows-AVX2.zip", body)
        self.assertIn("https://github.com/owner/repo/tree/kh-v2.0.0-rc.1", body)
        self.assertNotIn("{", body)

    def test_body_starts_with_warning_only_for_rc(self):
        body = package_release.build_body("kh-v2.0.0-rc.5", "owner/repo")
        warning = package_release.RC_WARNING.format(base="2.0.0")
        self.assertTrue(body.startswith("> [!WARNING]\n> これは 2.0.0 のリリース候補版（rc）です。"))
        self.assertIn("> This is a release candidate for 2.0.0.", body)

        final = package_release.build_body("kh-v2.0.0", "owner/repo")
        self.assertNotIn("[!WARNING]", final)
        self.assertNotIn("release candidate", final)
        # 版名と断り書きのほかは、rc と正式版で同じ本文になる。
        self.assertEqual(body.removeprefix(warning).replace("2.0.0-rc.5", "2.0.0"), final)


if __name__ == "__main__":
    unittest.main()
