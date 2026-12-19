#!/usr/bin/env python3
"""USI option validation regression tests."""

# run_python_tests: split=4

import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest.mock import patch

import run_usi_cases as runner

FAKE_ENGINE = r"""
import os, sys, time
mode = os.environ.get("FAKE_USI_MODE", "normal")
multipv = 1
for line in sys.stdin:
    line = line.rstrip("\n")
    if line == "usi":
        if mode == "slow_usiok":
            time.sleep(5.5)
        if mode == "exit_on_usi":
            sys.exit(0)
        print("option name Threads type spin default 1 min 1 max 4", flush=True)
        print("option name DebugOutput type check default false", flush=True)
        print("option name Mode type combo default normal var normal var quality first", flush=True)
        print("option name Path type string default <empty>", flush=True)
        print("option name Clear Hash type button", flush=True)
        print("option name MultiPV type spin default 1 min 1 max 8", flush=True)
        print("usiok", flush=True)
    elif line.startswith("setoption") and mode == "reject":
        print("Error! : simulated option rejection", flush=True)
    elif line.startswith("setoption") and mode == "reject_info":
        print("info string No such option: simulated rejection", flush=True)
    elif line.startswith("setoption name MultiPV value "):
        multipv = int(line.rsplit(" ", 1)[1])
    elif line == "isready":
        if mode == "slow_readyok":
            time.sleep(10.5)
        print("readyok", flush=True)
    elif line.startswith("go byoyomi "):
        # 通常 go は MultiPV 本の multipv 行の後に最善の手順と bestmove を返す。MultiPV=1 では multipv を付けない。
        if multipv > 1:
            print("info depth 1 score mate 5 multipv 1 pv 2g2f 8c8d 2f2e 8d8e 2e2d", flush=True)
            print("info depth 3 score mate 3 multipv 1 pv 7g7f 3c3d 2g2f", flush=True)
            print("info depth 3 score mate 5 multipv 2 pv 2g2f 8c8d 2f2e 8d8e 2e2d", flush=True)
            print("info string kh_pv_quality exit=root_retsq_line origin=root_retsq_line", flush=True)
            print("info score mate 3 pv 7g7f 3c3d 2g2f", flush=True)
        else:
            print("info depth 1 score mate 5 pv 2g2f 8c8d 2f2e 8d8e 2e2d", flush=True)
            print("info score mate 3 pv 7g7f 3c3d 2g2f", flush=True)
        print("bestmove " + ("2g2f" if mode == "byoyomi_bestmove_mismatch" else "7g7f"), flush=True)
    elif line.startswith("go "):
        if mode == "search_error":
            print("info string Error: search failed", flush=True)
        if mode == "root_only":
            print("info nodes 9 string kh_mate_proof status=proven pv=root_only root=7g7f", flush=True)
            print("checkmate 7g7f", flush=True)
        elif mode in {"proof_only", "proof_missing", "proof_interrupted"}:
            if mode != "proof_missing":
                reason = "incomplete" if mode == "proof_interrupted" else "disabled"
                print("info nodes 9 string kh_mate_proof status=proven pv=unavailable reason=" + reason + " root=7g7f", flush=True)
            print("checkmate notimplemented", flush=True)
        else:
            print("checkmate 7g7f", flush=True)
    elif line == "quit":
        break
"""


class OptionIntegrationTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.engine = self.root / "engine"
        self.engine.write_text("#!" + sys.executable + "\n" + FAKE_ENGINE)
        self.engine.chmod(0o755)
        self.case = {
            "suite": "test",
            "name": "test#0",
            "sfen": "synthetic",
            "expected": {"result": "proven"},
            "engine_opts": {},
            "time_limit": None,
        }

    def run_case(self, suite=None, overrides=None, mode="normal"):
        case = self.case | {"engine_opts": suite or {}}
        with patch.dict(os.environ, {"FAKE_USI_MODE": mode}):
            return runner.run_case(self.engine, case, 0, overrides or {}, 2, 100, False, False, self.root / "logs")

    def test_slow_handshake_does_not_fail(self):
        # 旧い待ち時間(usiok 5 秒、readyok 10 秒)を超える応答でも handshake_failed にしない。
        # 直列に待つと16秒かかるので、遅延ごとに別の engine を同時に動かす。mode は環境変数でなく engine に埋め込む。
        def run(mode):
            engine = self.root / mode
            source = FAKE_ENGINE.replace('os.environ.get("FAKE_USI_MODE", "normal")', repr(mode))
            engine.write_text("#!" + sys.executable + "\n" + source)
            engine.chmod(0o755)
            return runner.run_case(engine, self.case, 0, {}, 2, 100, False, False, self.root / f"logs-{mode}")

        modes = ("slow_usiok", "slow_readyok")
        with ThreadPoolExecutor(max_workers=len(modes)) as pool:
            for mode, row in zip(modes, pool.map(run, modes)):
                with self.subTest(mode=mode):
                    self.assertEqual(row["status"], "pass", row["reasons"])
                    self.assertNotIn("handshake_failed", row["reasons"])

    def test_jobs_keep_case_order_and_results(self):
        case_file = self.root / "cases.yaml"
        tests = [{"sfen": f"synthetic{i}", "max_mate_len": i % 2} for i in range(6)]
        case_file.write_text(json.dumps({"suite": {"tests": tests}}))

        def run(jobs):
            command = [sys.executable, runner.__file__, str(case_file), "-e", str(self.engine), "--threads", "1"]
            proc = subprocess.run(command + ["--jobs", str(jobs)], capture_output=True, text=True, check=False)
            rows = [json.loads(line) for line in proc.stdout.splitlines()]
            for row in rows:
                del row["elapsed_ms"]
            return proc.returncode, rows, proc.stderr

        serial = run(1)
        self.assertEqual(serial[0], 1)
        self.assertEqual([row["status"] for row in serial[1]], ["fail", "pass"] * 3)
        self.assertEqual(run(4), serial)

    def test_exited_engine_fails_handshake_immediately(self):
        start = time.monotonic()
        row = self.run_case(mode="exit_on_usi")
        self.assertLess(time.monotonic() - start, 10.0)
        self.assertEqual(row["status"], "fail")
        self.assertIn("handshake_failed", row["reasons"])

    def test_handshake_timeouts_are_load_tolerant(self):
        self.assertGreaterEqual(runner.USIOK_TIMEOUT_SEC, 30.0)
        self.assertGreaterEqual(runner.ready_timeout_sec({}), 60.0)

    def test_proof_only_is_not_a_checkmate_and_requires_exact_marker(self):
        for mode, proof in (("proof_only", False), ("proof_missing", False), ("proof_interrupted", False)):
            with self.subTest(mode=mode):
                row = self.run_case(mode=mode)
                self.assertEqual(row["status"], "fail")
                self.assertEqual(row["result"], "checkmate notimplemented")
                self.assertIsNone(row["mate_len"])
                self.assertEqual(row["proof_without_pv"], proof)
                self.assertIn("not_checkmate", row["reasons"])
        self.assertIsNone(runner.parse_mate_len("checkmate notimplemented"))
        self.assertIsNone(runner.parse_mate_len("checkmate bogus"))
        self.assertEqual(runner.parse_mate_len("checkmate 7g7f 3c3d"), 2)
        self.assertEqual(runner.judge("checkmate notimplemented", None, {"result": "final"}, False)[0], "fail")

    def test_allow_timeout_keeps_expected_checks(self):
        judge = runner.judge
        self.assertEqual(judge("checkmate timeout", None, {"result": "timeout"}, True), ("timeout", []))
        self.assertEqual(judge("checkmate timeout", None, {"result": "timeout"}, False), ("pass", []))
        self.assertEqual(judge("checkmate timeout", None, {"result": "proven"}, True), ("fail", ["not_checkmate"]))
        self.assertEqual(judge("checkmate timeout", None, {"result": "final"}, True), ("fail", ["not_final"]))
        self.assertEqual(judge("checkmate timeout", None, {"result": "proven"}, False), ("fail", ["not_checkmate"]))

    def test_expected_exit_detects_fallback(self):
        expected = {"result": "proven", "exit": ["refinement_goal", "no_refinement"]}
        quality = ["kh_pv_quality exit=fail_safe repair_budget_hit=none unused=0 terminal=strict"]
        self.assertEqual(runner.pv_exit_reason(quality), "fail_safe")
        self.assertIsNone(runner.pv_exit_reason([]))
        self.assertEqual(runner.judge("checkmate 7g7f", 1, expected, False, "no_refinement"), ("pass", []))
        self.assertEqual(
            runner.judge("checkmate 7g7f", 1, expected, False, "fail_safe"), ("fail", ["pv_exit_mismatch"])
        )
        self.assertEqual(runner.judge("checkmate 7g7f", 1, expected, False, None), ("fail", ["pv_exit_mismatch"]))
        self.assertEqual(
            runner.judge("checkmate 7g7f", 1, {"result": "proven", "exit": "no_refinement"}, False, "no_refinement"),
            ("pass", []),
        )

    def test_go_kind_selects_command_and_judges_multipv1(self):
        prefix = {"result": "proven", "mate_len": 3, "pv_prefix": "7g7f 3c3d"}
        for go, opts, mode, status, reasons in (
            ("mate", {"MultiPV": 3}, "normal", "fail", ["wrong_len", "pv_prefix_mismatch"]),
            ("byoyomi", {"MultiPV": 3}, "normal", "pass", []),
            ("byoyomi", {}, "normal", "pass", []),
            ("byoyomi", {"MultiPV": 3}, "byoyomi_bestmove_mismatch", "fail", ["bestmove_mismatch"]),
        ):
            with self.subTest(go=go, opts=opts, mode=mode):
                case = self.case | {"go": go, "engine_opts": opts, "expected": prefix}
                with patch.dict(os.environ, {"FAKE_USI_MODE": mode}):
                    row = runner.run_case(self.engine, case, 0, {}, 2, 100, False, False, self.root / "logs")
                self.assertEqual((row["status"], row["reasons"]), (status, reasons))
                self.assertEqual(row["go"], go)
                self.assertIn(f"> go {go} 100", Path(row["log_path"]).read_text())
                if go == "byoyomi":
                    self.assertEqual((row["pv"], row["mate_len"]), ("7g7f 3c3d 2g2f", 3))
                    self.assertEqual(row["sent_options"].get("MultiPV"), "3" if opts else None)
                else:
                    self.assertIsNone(row["pv"])

    def test_unknown_expected_result_fails(self):
        self.assertIn("unknown_expected_result", runner.judge("checkmate 7g7f", 1, {"result": "prooven"}, False)[1])

    def test_load_cases_rejects_unknown_keys_and_values(self):
        sfen = "4k4/9/9/9/9/9/9/9/4K4 b - 1"
        bad = {
            "mate_length": f"  tests:\n    - sfen: {sfen}\n      mate_length: 3\n",
            "result": f"  tests:\n    - sfen: {sfen}\n      result: prooven\n",
            "suite": f"  tests_typo: []\n  tests:\n    - sfen: {sfen}\n",
            "exit": f"  tests:\n    - sfen: {sfen}\n      exit: 3\n",
            "go": f"  tests:\n    - sfen: {sfen}\n      go: infinite\n",
            "byoyomi_nomate": f"  tests:\n    - sfen: {sfen}\n      go: byoyomi\n      nomate: true\n",
            "suite_go": f"  go: matte\n  tests:\n    - sfen: {sfen}\n",
        }
        with tempfile.TemporaryDirectory() as tmp:
            for name, body in bad.items():
                path = Path(tmp) / f"{name}.yaml"
                path.write_text("s:\n" + body, encoding="utf-8")
                with self.subTest(name=name), self.assertRaises(ValueError):
                    runner.load_cases(path)
            ok = Path(tmp) / "ok.yaml"
            ok.write_text(
                f"s:\n  go: byoyomi\n  tests:\n    - sfen: {sfen}\n      result: proven\n      exit: fail_safe\n"
                f"    - sfen: {sfen}\n      go: mate\n      nomate: true\n"
            )
            self.assertEqual([case["go"] for case in runner.load_cases(ok)[1]], ["byoyomi", "mate"])

    def test_cli_exits_2_for_invalid_case_file_or_zero_cases(self):
        sfen = "4k4/9/9/9/9/9/9/9/4K4 b - 1"
        files = {
            "typo.yaml": f"s:\n  tests:\n    - sfen: {sfen}\n      mate_length: 3\n",
            "empty.yaml": "s:\n  tests: []\n",
        }
        with tempfile.TemporaryDirectory() as tmp:
            for name, body in files.items():
                path = Path(tmp) / name
                path.write_text(body, encoding="utf-8")
                proc = subprocess.run(
                    [sys.executable, runner.__file__, str(path), "-e", "/nonexistent", "--threads", "1"],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                with self.subTest(name=name):
                    self.assertEqual(proc.returncode, 2, proc.stderr)

    def test_root_only_proof_returns_first_move_without_claiming_length(self):
        row = self.run_case(mode="root_only")
        self.assertEqual(row["result"], "checkmate 7g7f")
        self.assertTrue(row["proof_without_pv"])
        self.assertIsNone(row["mate_len"])
        self.assertEqual(runner.judge("checkmate 7g7f", None, {"result": "final"}, False)[0], "pass")

    def test_exact_mate_len_requires_equality(self):
        expected = {"result": "proven", "mate_len": 9}
        self.assertEqual(runner.judge("checkmate 7g7f", 9, expected, False), ("pass", []))
        for got in (7, 11):
            self.assertEqual(runner.judge("checkmate 7g7f", got, expected, False), ("fail", ["wrong_len"]))
        self.assertIn("wrong_len", runner.judge("checkmate 7g7f", None, expected, False)[1])

    def test_valid_types_and_cli_override(self):
        row = self.run_case(
            {"Threads": 2, "Mode": "normal"},
            {"Threads": "4", "Mode": "quality first", "Path": "foo bar", "Clear Hash": ""},
        )
        self.assertEqual(row["status"], "pass", row["reasons"])
        self.assertEqual(row["sent_options"]["Threads"], "4")
        self.assertEqual(row["sent_options"]["Mode"], "quality first")
        self.assertEqual(row["sent_options"]["Path"], "foo bar")
        self.assertEqual(row["skipped_options"], {})

    def test_known_compatibility_options_are_skipped_and_recorded(self):
        row = self.run_case({"PostSearchCount": 0, "GenerateAllLegalMoves": True, "YozumePrintLevel": 0})
        self.assertEqual(row["status"], "pass")
        self.assertEqual(
            row["skipped_options"], {"PostSearchCount": "0", "GenerateAllLegalMoves": "true", "YozumePrintLevel": "0"}
        )
        self.assertNotIn("PostSearchCount", row["sent_options"])
        self.assertNotIn("setoption name PostSearchCount", Path(row["log_path"]).read_text())

    def test_unknown_explicit_or_suite_typo_fails_before_search(self):
        for suite, overrides in (
            ({}, {"Misspelled": "1"}),
            ({"Misspelled": 1}, {}),
            ({"PostSearchCount": 0}, {"PostSearchCount": "0"}),
            ({"PostSearchCount": "bogus"}, {}),
            ({"GenerateAllLegalMoves": "ture"}, {}),
            ({"YozumePrintLevel": -1}, {}),
        ):
            with self.subTest(suite=suite, overrides=overrides):
                row = self.run_case(suite, overrides)
                self.assertEqual(row["status"], "fail")
                self.assertIn("option_error", row["reasons"])
                self.assertTrue(row["option_errors"])
                self.assertIsNone(row["result"])
                self.assertNotIn("> go ", Path(row["log_path"]).read_text())

    def test_other_nonnegative_compatibility_value_is_recorded(self):
        row = self.run_case({"PostSearchCount": 500})
        self.assertEqual(row["status"], "pass")
        self.assertEqual(row["skipped_options"], {"PostSearchCount": "500"})

    def test_invalid_type_or_range_fails_before_search(self):
        for name, value in (
            ("Threads", "0"),
            ("Threads", "5"),
            ("Threads", "1.5"),
            ("DebugOutput", "yes"),
            ("Mode", "missing"),
            ("Clear Hash", "true"),
            ("Path", "line\nbreak"),
        ):
            with self.subTest(name=name, value=value):
                row = self.run_case(overrides={name: value})
                self.assertEqual(row["status"], "fail")
                self.assertIn("option_error", row["reasons"])
                self.assertNotIn("> go ", Path(row["log_path"]).read_text())

    def test_engine_error_is_not_ignored(self):
        for mode in ("reject", "reject_info", "search_error"):
            with self.subTest(mode=mode):
                row = self.run_case(overrides={"Threads": "1"}, mode=mode)
                self.assertEqual(row["status"], "fail")
                self.assertTrue(row["option_errors"])

    def test_reused_process_preserves_option_failure_and_skips_search(self):
        with patch.dict(os.environ, {"FAKE_USI_MODE": "normal"}):
            session = runner.ReusedUsiProcess(self.engine, {}, {"Unknown": "1"})
            try:
                for index in (0, 1):
                    row = session.run(self.case, index, {"Unknown": "1"}, 2, 100, False, self.root / "reuse")
                    self.assertEqual(row["status"], "fail")
                    self.assertIn("option_error", row["reasons"])
                    self.assertNotIn("> go ", Path(row["log_path"]).read_text())
            finally:
                session.close()

    def test_reused_process_records_skipped_options_on_each_result(self):
        suite = {"PostSearchCount": 0}
        with patch.dict(os.environ, {"FAKE_USI_MODE": "normal"}):
            session = runner.ReusedUsiProcess(self.engine, suite, {"Threads": "1"})
            try:
                for index in (0, 1):
                    row = session.run(
                        self.case | {"engine_opts": suite}, index, {"Threads": "1"}, 2, 100, False, self.root / "reuse"
                    )
                    self.assertEqual(row["status"], "pass")
                    self.assertEqual(row["skipped_options"], {"PostSearchCount": "0"})
                    self.assertEqual(row["sent_options"]["Threads"], "1")
            finally:
                session.close()

    def test_cli_returns_failure_for_explicit_unsupported_option(self):
        case = self.root / "suite.yaml"
        case.write_text("test:\n  tests:\n    - sfen: synthetic\n      result: proven\n")
        proc = subprocess.run(
            [
                sys.executable,
                str(Path(runner.__file__)),
                str(case),
                "--engine",
                str(self.engine),
                "--threads",
                "1",
                "--option",
                "Misspelled=1",
                "--mate-time-ms",
                "100",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 1, proc.stderr)
        row = json.loads(proc.stdout)
        self.assertIn("option_error", row["reasons"])

        malformed = subprocess.run(
            [
                sys.executable,
                str(Path(runner.__file__)),
                str(case),
                "--engine",
                str(self.engine),
                "--threads",
                "1",
                "--option",
                "Misspelled",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(malformed.returncode, 2)
        self.assertIn("--option requires NAME=VALUE", malformed.stderr)

    def test_cli_requires_threads(self):
        case = self.root / "suite.yaml"
        case.write_text("test:\n  tests:\n    - sfen: synthetic\n      result: proven\n")
        script_dir = Path(runner.__file__).parent
        proc = subprocess.run(
            [sys.executable, str(script_dir / "run_usi_cases.py"), str(case), "--engine", str(self.engine)],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 2, proc.stderr)
        self.assertIn("--threads is required", proc.stderr)

    def test_cli_print_schema_and_list_cases_do_not_require_threads(self):
        case = self.root / "suite.yaml"
        case.write_text("test:\n  tests:\n    - sfen: synthetic\n      result: proven\n")
        script = Path(runner.__file__)
        for args in (["--print-schema"], [str(case), "--list-cases"]):
            with self.subTest(args=args):
                proc = subprocess.run([sys.executable, str(script), *args], capture_output=True, text=True, check=False)
                self.assertEqual(proc.returncode, 0, proc.stderr)


class OptionDeclarationTest(unittest.TestCase):
    def test_malformed_or_duplicate_declarations_fail_validation(self):
        declarations = runner.option_declarations(
            [
                "option name Threads type spin default 1 min 1 max 8",
                "option name Threads type spin default 1 min 1 max 8",
            ]
        )
        self.assertIsNotNone(runner.option_validation_error(*declarations["Threads"], "1"))
        self.assertIsNotNone(runner.option_validation_error("spin", "default 1 min 1", "1"))
        self.assertIsNone(runner.option_validation_error("spin", "default 1 max 8 min 1", "8"))


class ConstructionModeTest(unittest.TestCase):
    def test_relax_widens_bound_and_drops_path_keys(self):
        expected = {"result": "proven", "mate_len": 11, "exit": "root_retsq_line", "pv_prefix": ["7g7f"]}
        relaxed = runner.relax_for_construction(expected, 2)
        self.assertEqual(relaxed, {"result": "proven", "max_mate_len": 13, "no_fallback_origin": True})
        self.assertEqual(runner.judge("checkmate " + " ".join(["7g7f"] * 13), 13, relaxed, False)[0], "pass")
        self.assertEqual(runner.judge("checkmate " + " ".join(["7g7f"] * 15), 15, relaxed, False)[1], ["too_long"])

    def test_known_construction_gap_overrides_margin(self):
        expected = {"result": "proven", "mate_len": 15, "construction_max_mate_len": 19}
        self.assertEqual(runner.relax_for_construction(expected, 2)["max_mate_len"], 19)

    def test_fallback_origin_fails(self):
        relaxed = runner.relax_for_construction({"result": "proven", "max_mate_len": 3}, 2)
        status = runner.judge("checkmate 7g7f", 1, relaxed, False, "shorten_failed_with_fallback", "fallback")
        self.assertEqual(status, ("fail", ["fallback_origin"]))
        self.assertEqual(runner.judge("checkmate 7g7f", 1, relaxed, False, None, "resolve_mate")[0], "pass")

    def test_parse_settings(self):
        self.assertEqual(runner.parse_settings(["root_retsq_line=false", "x=3"]), {"root_retsq_line": False, "x": 3})
        with self.assertRaises(ValueError):
            runner.parse_settings(["root_retsq_line=nope"])


if __name__ == "__main__":
    unittest.main()
