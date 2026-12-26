#!/usr/bin/env python3
import struct
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

import build_shogidroid2_apk as apk


class VersionCodeTest(unittest.TestCase):
    def test_rc_is_below_release_and_increases(self) -> None:
        codes = [apk.version_code(v) for v in ("1.1.1", "2.0.0-rc.1", "2.0.0-rc.4", "2.0.0", "2.0.1", "2.1.0")]
        self.assertEqual(codes, sorted(codes))
        self.assertEqual(apk.version_code("2.0.0-rc.4"), 2_000_004)
        self.assertEqual(apk.version_code("2.0.0"), 2_000_099)

    def test_rejects_unknown_format(self) -> None:
        for version in ("2.0", "2.0.0-beta.1", "2.100.0", "2.0.0-rc.99"):
            with self.assertRaises(apk.BuildError, msg=version):
                apk.version_code(version)


class ConfigTest(unittest.TestCase):
    def test_engine_version_reads_single_define(self) -> None:
        self.assertEqual(apk.engine_version('#define ENGINE_VERSION "2.0.0-rc.4"\n'), "2.0.0-rc.4")
        with self.assertRaises(apk.BuildError):
            apk.engine_version("")

    def test_parse_abis_keeps_supported_order(self) -> None:
        self.assertEqual(apk.parse_abis("x86_64,arm64-v8a"), ["arm64-v8a", "x86_64"])
        with self.assertRaises(apk.BuildError):
            apk.parse_abis("armeabi-v7a")


class ToolchainTest(unittest.TestCase):
    def test_uses_only_pinned_sdk(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            sdk = Path(tmp)
            (sdk / "build-tools/99.0.0").mkdir(parents=True)
            (sdk / "platforms/android-99").mkdir(parents=True)
            with self.assertRaises(apk.BuildError):
                apk.find_build_tools(sdk)
            with self.assertRaises(apk.BuildError):
                apk.find_android_jar(sdk)

    def test_missing_pgo_profile_fails(self) -> None:
        self.assertEqual(apk.pgo_arguments(None), [])
        with self.assertRaises(apk.BuildError):
            apk.pgo_arguments(Path("/nonexistent/kh.profdata"))


class ResourceTest(unittest.TestCase):
    def test_enginelist_matches_library_and_abis(self) -> None:
        root = ET.fromstring(apk.enginelist_xml(["arm64-v8a", "x86_64"], "2.0.0"))
        engine = root.find("engine")
        self.assertIsNotNone(engine)
        self.assertEqual(engine.get("filename"), apk.LIBRARY_NAME)
        self.assertEqual(engine.get("target"), "arm64-v8a|x86_64")
        self.assertEqual(engine.get("name"), "KomoringHeights 2.0.0")
        self.assertTrue(engine.get("assets"))

    def test_manifest_template_is_filled(self) -> None:
        template = (apk.PROJECT / "AndroidManifest.xml").read_text(encoding="utf-8")
        manifest = apk.manifest_xml(template, apk.DEFAULT_PACKAGE)
        self.assertNotIn("@PACKAGE@", manifest)
        self.assertIn("intent.shogi.provider.ENGINE", manifest)
        self.assertIn('android:extractNativeLibs="true"', manifest)
        with self.assertRaises(apk.BuildError):
            apk.manifest_xml(template, "nodot")

    def test_largest_png_in_ico(self) -> None:
        png = b"\x89PNG\r\n\x1a\nbig"
        small = b"\x89PNG\r\n\x1a\ns"
        header = struct.pack("<HHH", 0, 1, 2)
        first = 6 + 16 * 2
        entries = struct.pack("<BBBBHHII", 16, 16, 0, 0, 1, 32, len(small), first)
        entries += struct.pack("<BBBBHHII", 0, 0, 0, 0, 1, 32, len(png), first + len(small))
        self.assertEqual(apk.largest_png_in_ico(header + entries + small + png), png)


if __name__ == "__main__":
    unittest.main()
