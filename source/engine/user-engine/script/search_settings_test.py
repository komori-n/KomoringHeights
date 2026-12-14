"""search_settings.py の変換規則とファイル書き出しを検査する。"""

import json
import tempfile
import unittest
from pathlib import Path

import search_settings as target


class SplitEnvTest(unittest.TestCase):
    def test_legacy_variables_become_json_keys_and_leave_the_environment(self):
        env = {
            "PATH": "/usr/bin",
            "KH_PV_TRACE": "1",
            "KH_PV_WORK_LIMITS": "pv_nodes=1",
            "KH_PV_CAPTURE": "/tmp/f.bin",
            "KH_PV_OBSERVE_RESIDENT": "1",
        }
        rest, settings = target.split_env(env)
        self.assertEqual(rest, {"PATH": "/usr/bin", "KH_PV_OBSERVE_RESIDENT": "1"})
        self.assertEqual(
            settings,
            {
                "diag_pv_trace": True,
                "diag_pv_work_limits": "pv_nodes=1",
                "diag_pv_capture": "/tmp/f.bin",
            },
        )


class SplitOptionsTest(unittest.TestCase):
    def test_legacy_usi_options_become_json_keys(self):
        options = {
            "Threads": "4",
            "DebugOutput": "false",
            "FinalEntryStats": "true",
            "TtMoveStats": True,
            "PvCorridor": "true",
            "PvLengthFirst": "false",
            "PvDiagnostics": "true",
        }
        rest, settings = target.split_options(options)
        self.assertEqual(rest, {"Threads": "4"})
        self.assertEqual(
            settings,
            {
                "diag_debug_output": False,
                "pv_length_first": False,
            },
        )

    def test_repair_option_moves_to_json_key(self):
        for value, enabled in (("Off", False), ("On", True), ("x1", True), ("x2", True), ("x4", True)):
            self.assertEqual(target.split_options({"PvCertifiedRepair": value}), ({}, {"pv_certified_repair": enabled}))
        with self.assertRaises(ValueError):
            target.split_options({"PvCertifiedRepair": "off"})

    def test_final_pv_options_move_to_pv_mode(self):
        cases = [
            ({"FinalPvConstruction": "false"}, "Off"),
            ({"FinalPvConstruction": False, "PvValidation": "false"}, "Off"),
            ({"PvValidation": "false"}, "Fast"),
            ({"PvValidation": "false", "PvConstructionMode": "ValidityFirst"}, "Fast"),
            ({"PvConstructionMode": "QualityFirst", "PvValidation": "true", "FinalPvConstruction": "true"}, "Quality"),
        ]
        for options, mode in cases:
            self.assertEqual(target.split_options({"Threads": "1", **options}), ({"Threads": "1", "PvMode": mode}, {}))
        self.assertEqual(target.split_options({"PvMode": "Fast"}), ({"PvMode": "Fast"}, {}))
        with self.assertRaises(ValueError):
            target.split_options({"PvMode": "Fast", "PvValidation": "false"})
        for removed in ("ValidityFirst", "Strict"):
            with self.assertRaises(ValueError):
                target.split_options({"PvConstructionMode": removed})

    def test_invalid_boolean_is_rejected(self):
        with self.assertRaises(ValueError):
            target.split_options({"DebugOutput": "maybe"})


class WriteSettingsTest(unittest.TestCase):
    def test_same_content_gives_the_same_file_and_merges_the_base_file(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            base = directory / "eval.json"
            base.write_text(json.dumps({"pt_values": [1], "diag_pv_trace": False}))
            first = target.write_settings_file({"diag_pv_trace": True}, base, directory)
            second = target.write_settings_file({"diag_pv_trace": True}, base, directory)
            self.assertEqual(first, second)
            self.assertEqual(json.loads(first.read_text()), {"pt_values": [1], "diag_pv_trace": True})

    def test_non_object_base_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp) / "eval.json"
            base.write_text("[1]")
            with self.assertRaises(ValueError):
                target.write_settings_file({"diag_pv_trace": True}, base, Path(temp))


class ApplyToOptionsTest(unittest.TestCase):
    def test_priority_is_settings_then_legacy_options_then_defaults(self):
        with tempfile.TemporaryDirectory() as temp:
            result = target.apply_to_options(
                {"DebugOutput": "false", "PvLengthFirst": "true"},
                {"pv_length_first": False},
                Path(temp),
                defaults={"diag_debug_output": True, "diag_pv_trace": False},
            )
            written = json.loads(Path(result["SearchParameterFile"]).read_text())
        self.assertEqual(written, {"diag_debug_output": False, "diag_pv_trace": False, "pv_length_first": False})
        self.assertNotIn("DebugOutput", result)
        self.assertNotIn("PvLengthFirst", result)

    def test_nothing_to_apply_keeps_the_options(self):
        self.assertEqual(target.apply_to_options({"Threads": "2"}), {"Threads": "2"})
        # 設定キーが無くても、旧名は新しい USI オプションへ変換する。
        self.assertEqual(
            target.apply_to_options({"Threads": "2", "PvValidation": "false"}), {"Threads": "2", "PvMode": "Fast"}
        )


class DeprecationWarningTest(unittest.TestCase):
    def test_detects_engine_deprecation_warnings_only(self):
        self.assertTrue(
            target.is_deprecation_warning(
                "info string warning: USI option DebugOutput is deprecated and will be removed; use the "
                "diag_debug_output key of SearchParameterFile"
            )
        )
        self.assertTrue(
            target.is_deprecation_warning(
                "info string warning: environment variable KH_PV_TRACE is deprecated and will be removed; use "
                "the diag_pv_trace key of SearchParameterFile"
            )
        )
        self.assertFalse(target.is_deprecation_warning("info string warning: something else"))
        self.assertFalse(target.is_deprecation_warning("info string pv construction start"))


if __name__ == "__main__":
    unittest.main()
