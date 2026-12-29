import os
import queue
import re
import subprocess
import threading
import unittest

import normal_engine
import run_usi_cases as runner
import search_settings

ENGINE = normal_engine.engine_path()
HISTORY = "k8/9/3+R5/9/9/9/8+B/9/9 b Rb4g4s4n4l18p 1 moves 6c9c 9a8a"
ONE_MOVE = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1 moves 7g8f 9e8d R*8e 8d7c R*7d 7c6b"
CERTIFIED = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1"
CAPTURE_HISTORY = "5+R1pk/7P1/6S2/6Br1/9/9/2K6/9/r8 b - 1 moves "
CAPTURE_CYCLE = "4a4b 2d2e 4b4a 2e2d "
CAPTURE_TAIL = "2b2a+ 2d2a 4a4b 2a2d P*2b 9i8i 4b4c 8i9i"
CAPTURE_TREE_HISTORY = (
    "9/1s7/9/5B3/5Bg2/5+R3/8k/9/6S2 b r3g2s4n4l18p 7 moves "
    "4d5e 3e2e 5e4d 2e3e 4d5e 3e2e 5e4d 2e3e "
    "4f3e 8b9a G*1f 1g1f 4d5e 1f1g 3e4f 9a8b"
)

# 高負荷で 5 倍以上遅くなっても通常の探索・手順構築が時間切れにならない上限。
# 完了すれば即座に返るため、通常実行の所要時間は伸びない。
GO_MATE_TIME_MS = 180000
WAIT_TIMEOUT_SEC = 240

# 手順構築を確実に失敗させる設定。fallback と、構築を省く根の返却則の読みが失敗を隠さないよう止める。
# 修復で根が健全になると、修復の手順で構築が成功するので、構築を失敗させる設定では修復を止める。
DISABLE_REPAIR_KEY = "diag_pv_disable_proof_cycle_repair"
FAILED_PV_SETTINGS = {
    "root_retsq_line": False,
    "diag_pv_work_limits": "pv_nodes=1",
    search_settings.DISABLE_FAIL_SAFE_KEY: True,
    DISABLE_REPAIR_KEY: True,
}

PV_QUALITY = re.compile(
    r"kh_pv_quality exit=(?P<exit>[a-z_]+) origin=(?P<origin>resolve_mate|repair_walk|fallback|line_readback|root_retsq_line|root_retsq_bound|none) repair_budget_hit=(?P<budget>nodes|calls|none) "
    r"unused=(?P<unused>\d+|unknown) terminal=(?P<terminal>[a-z_]+) "
    r"rolled_back=(?P<rolled_back>\d+) session_exits=(?P<session_exits>[a-z_]+(?:,[a-z_]+)*) "
    r"stopped=(?P<stopped>none|search|pv_budget)"
)


class FinalPvUsiTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        reason = normal_engine.problem()
        if reason is None:
            return
        if normal_engine.allow_missing():
            raise unittest.SkipTest(f"{normal_engine.ALLOW_ENV}=1: {reason}")
        raise AssertionError(reason)

    def run_case(self, sfen, options, timeout=WAIT_TIMEOUT_SEC, mate_time_ms=GO_MATE_TIME_MS):
        case = {
            "suite": "test",
            "name": "test",
            "sfen": sfen,
            "expected": {"result": "proven"},
            "engine_opts": {},
            "time_limit": None,
        }
        return runner.run_case(
            ENGINE.resolve(),
            case,
            0,
            {"Threads": "1", "USI_Hash": "16", **options},
            timeout,
            mate_time_ms,
            False,
            False,
            None,
        )

    def assert_pv_quality(self, row, terminal=None):
        """最終応答につき kh_pv_quality が1行だけ出て、項目の形式が固定されていることを確認する。"""
        self.assertEqual(len(row["pv_quality"]), 1, row["pv_quality"])
        match = PV_QUALITY.fullmatch(row["pv_quality"][0])
        self.assertIsNotNone(match, row["pv_quality"])
        if terminal is not None:
            self.assertEqual(match["terminal"], terminal)
        return match

    def test_history_proof_only_and_full_solution(self):
        skipped = self.run_case(HISTORY, {"PvMode": "Off"})
        self.assertRegex(skipped["result"], r"checkmate [1-9][a-i][1-9][a-i]\+?|checkmate [PLNSGBR]\*[1-9][a-i]")
        self.assertTrue(skipped["proof_without_pv"])
        self.assertIsNone(skipped["mate_len"])
        self.assertEqual(skipped["status"], "fail")
        self.assertGreater(skipped["nodes"], 0)
        self.assertEqual(skipped["proof_nodes"], skipped["nodes"])
        self.assertGreaterEqual(skipped["proof_elapsed_ms"], 0)
        completed = self.run_case(HISTORY, {"PvMode": "Quality"})
        self.assertEqual(completed["status"], "pass")
        self.assertEqual(completed["result"], "checkmate R*7a")
        self.assertFalse(completed["proof_without_pv"])
        self.assert_pv_quality(skipped, terminal="invalid")
        # 3回現れた局面が無い履歴なので、証明直後の返却則の読みが手順を採る。
        self.assertEqual(self.assert_pv_quality(completed, terminal="strict")["origin"], "root_retsq_line")

    def test_disabled_one_move_mate_remains_valid(self):
        row = self.run_case(ONE_MOVE, {"PvMode": "Off"})
        self.assertEqual(row["status"], "pass")
        self.assertEqual(row["result"], "checkmate 7d7b+")
        self.assertFalse(row["proof_without_pv"])
        self.assert_pv_quality(row)

    def test_default_preserves_certified_terminal(self):
        row = self.run_case(CERTIFIED, {})
        self.assertEqual(row["status"], "pass")
        self.assertEqual(row["result"], "checkmate R*8e 9e8e R*8f 8e9e 4b5a")
        self.assertFalse(row["proof_without_pv"])
        self.assert_pv_quality(row)

    def test_length_first_shorter_line_can_leave_more_pieces(self):
        sfen = "9/5G2k/7R1/9/5B3/9/9/9/9 b N 1"
        results = {}
        for enabled in (False, True, None):
            env = os.environ.copy()
            # 長さ優先の根の採用を確かめるので、構築を省く根の読みを止める。
            settings = {"root_retsq_line": False}
            if enabled is not None:
                settings["pv_length_first"] = enabled
            settings_file = search_settings.write_settings_file(settings)
            proc = subprocess.Popen(
                [str(ENGINE.resolve())],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                bufsize=1,
                env=env,
            )
            lines = []
            out = queue.Queue()
            thread = threading.Thread(target=runner.enqueue_output, args=(proc, out), daemon=True)
            thread.start()
            try:
                runner.send(proc, "usi", lines)
                self.assertEqual(
                    runner.read_until(out, lambda x: x == "usiok", runner.HANDSHAKE_TIMEOUT_SEC, lines), "usiok"
                )
                setoptions = [
                    "Threads value 1",
                    "USI_Hash value 32",
                    f"SearchParameterFile value {settings_file}",
                ]
                for option in setoptions:
                    runner.send(proc, "setoption name " + option, lines)
                runner.send(proc, "isready", lines)
                self.assertEqual(
                    runner.read_until(out, lambda x: x == "readyok", runner.HANDSHAKE_TIMEOUT_SEC, lines), "readyok"
                )
                runner.send(proc, "position sfen " + sfen, lines)
                runner.send(proc, f"go mate {GO_MATE_TIME_MS}", lines)
                result = runner.read_until(out, lambda x: x.startswith("checkmate "), WAIT_TIMEOUT_SEC, lines)
                self.assertIsNotNone(result, "\n".join(lines))
                results[enabled] = result
            finally:
                if proc.poll() is None:
                    runner.send(proc, "quit", [])
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
                thread.join(timeout=5)
                proc.stdin.close()
                proc.stdout.close()
        # 余りが増えても短い手順を採るため、長さ優先の有無によらず3手の手順になる。
        self.assertEqual(results[False], "checkmate 2c3c+ 1b1a 3c3a")
        self.assertEqual(results[True], "checkmate 2c3c+ 1b1a 3c3a")
        self.assertEqual(results[None], results[True])

    def test_disabled_certified_terminal_preserves_real_history(self):
        sfen = CERTIFIED + " moves R*8e 9e8e R*8f 8e9e"
        row = self.run_case(sfen, {"PvMode": "Off"})
        self.assertEqual(row["status"], "pass")
        self.assertEqual(row["result"], "checkmate 4b5a")
        self.assertFalse(row["proof_without_pv"])

    def test_rank604_interposition_option_remains_effective(self):
        sfen = "9/9/9/9/4B4/5+R3/7+b1/7Sk/6S2 b r4g2s4n4l18p 1 moves 2h2g 1h2g B*4e 2g1g"
        enabled = self.run_case(sfen, {"PvRedundantInterposition": "true"})
        self.assertEqual(enabled["result"], "checkmate 5e4d")
        # 無効時は 5e4d の後の合駒も数えるので、5手になる。同じ手数の候補の順で変わるので、手順は固定しない。
        disabled = self.run_case(sfen, {"PvRedundantInterposition": "false"})
        self.assertEqual(disabled["mate_len"], 5, disabled["result"])

    def test_interposition_option_keeps_length_one_move_ahead(self):
        # issue #10。攻方の根と、その初手を指した玉方の根で、手数がちょうど1手減る。
        root = "8l/1+P3kg2/4psnp1/r4Pp1P/lNp4P1/3p2P2/1K2P4/3G2+b1L/L2R5 w BG3SN6Pgnp 1"
        for enabled, length in (("true", 13), ("false", 15)):
            with self.subTest(enabled=enabled):
                options = {"PvRedundantInterposition": enabled}
                before = self.run_case(root, options)
                self.assertEqual(before["mate_len"], length, before["result"])
                self.assertEqual(before["result"].split()[1], "3h6e")
                after = self.run_case(root + " moves 3h6e", options)
                self.assertEqual(after["mate_len"], length - 1, after["result"])

    def test_unused_piece_constraints_do_not_block_shorter_pv_rank982_length_first(self):
        # 余りの制約を外した案Lの効果。手数と余りは、1000問走査（dataset_version_id=2）の観測値である。
        # rank 982は、余りを悪化させない制約があると13手になっていた（長さ優先の有無によらない）。
        sfen = "9/7+s1/7k1/5B3/8+R/5N3/9/9/9 b Grb3g3s3n4l18p 1"
        row = self.run_case(sfen, {"PvLengthFirst": "true"})
        self.assertEqual(len(row["result"].split()) - 1, 11, row["result"])
        self.assert_pv_quality(row, "strict")

    def test_unused_piece_constraints_do_not_block_shorter_pv_rank982_no_length_first(self):
        sfen = "9/7+s1/7k1/5B3/8+R/5N3/9/9/9 b Grb3g3s3n4l18p 1"
        row = self.run_case(sfen, {"PvLengthFirst": "false"})
        self.assertEqual(len(row["result"].split()) - 1, 11, row["result"])
        self.assert_pv_quality(row, "strict")

    def test_unused_piece_constraints_do_not_block_shorter_pv_rank478(self):
        # rank 478は、長さ優先のANDが同長tieで余り最小を選ぶため、7手・余り0になる（以前は7手・余り1）。
        sfen = "9/2+R6/9/9/9/9/1+R7/5k1+L1/9 b G2b3g4s4n3l18p 1"
        row = self.run_case(sfen, {"PvLengthFirst": "true"})
        self.assertEqual(len(row["result"].split()) - 1, 7, row["result"])
        self.assertEqual(self.assert_pv_quality(row, "strict")["unused"], "0")

    def test_provisional_score_bounds_survive_disabled_or_failed_pv(self):
        base = "9/9/9/9/4B4/5+R3/7+b1/7Sk/6S2 b r4g2s4n4l18p 1 moves 2h2g 1h2g B*4e 2g1g"
        # verified: PvMode=Off の初手だけの手順が最終検証を通るか。玉方の根では初手の後に攻方の手番が残るため通らない。
        # base も、無駄合を除かない設定では、初手の後の合駒が応手に残るため通らない。
        for sfen, score, verified in (
            (base, "mate 5 lowerbound", False),
            (base + " 5e4d", "mate -4 upperbound", False),
            (ONE_MOVE, "mate 1 lowerbound", True),
        ):
            for failed, length_first in ((False, False), (False, True), (True, False), (True, True)):
                if failed and sfen == ONE_MOVE:
                    continue
                with self.subTest(score=score, failed=failed, length_first=length_first):
                    settings = {"diag_debug_output": True, "pv_length_first": length_first}
                    if failed:
                        settings.update(FAILED_PV_SETTINGS)
                    settings_file = search_settings.write_settings_file(settings)
                    options = {
                        "Threads": "1",
                        "USI_Hash": "16",
                        "MultiPV": "1",
                        "PvInterval": "1",
                        "PvRedundantInterposition": "false",
                        "PvMode": "Quality" if failed else "Off",
                        "SearchParameterFile": str(settings_file),
                    }
                    commands = ["usi"] + [f"setoption name {key} value {value}" for key, value in options.items()]
                    commands += ["isready", "position sfen " + sfen, "go", "wait", "quit"]
                    env = {key: value for key, value in os.environ.items() if not key.startswith("KH_PV_")}
                    result = subprocess.run(
                        [str(ENGINE.resolve())],
                        input="\n".join(commands) + "\n",
                        stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT,
                        text=True,
                        timeout=WAIT_TIMEOUT_SEC,
                        env=env,
                        check=True,
                    )
                    lines = result.stdout.splitlines()
                    self.assertTrue(any(f"score {score} " in line for line in lines), result.stdout)
                    self.assertFalse(any(" multipv" in line for line in lines), result.stdout)
                    marker = "pv construction incomplete;" if failed else "pv construction skipped:"
                    self.assertTrue(any(f"score {score} string {marker}" in line for line in lines), result.stdout)
                    if failed:
                        after_failure = result.stdout.split(marker, 1)[1]
                        self.assertIn(f"score {score} ", after_failure)
                        self.assertIn("bestmove resign", after_failure)
                    elif verified:
                        self.assertTrue(
                            any(line.startswith(f"info score {score} pv ") for line in lines), result.stdout
                        )
                    else:
                        # 最終検証に失敗した手順は主張しない。最終の info ... pv を出さず、初手だけを返す。
                        after_quality = result.stdout.split("kh_pv_quality ", 1)[1]
                        self.assertIn("terminal=invalid ", after_quality)
                        self.assertNotIn(" pv ", after_quality.split("\n", 1)[1])
                        self.assertRegex(after_quality, r"\nbestmove (?!resign)\S+\n")

    def test_multipv_preserves_conditional_bounds_when_root_score_is_unknown(self):
        base = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1"
        positions = ((base + " moves 7g8f 9e8d", False), (base + " moves R*8e", True))
        for sfen, defense in positions:
            for mate in (False, True):
                for failed in (False, True):
                    with self.subTest(defense=defense, mate=mate, failed=failed):
                        settings = {"diag_debug_output": True}
                        if failed:
                            settings.update(FAILED_PV_SETTINGS)
                        settings_file = search_settings.write_settings_file(settings)
                        options = {
                            "Threads": "1",
                            "USI_Hash": "16",
                            "MultiPV": "4",
                            "PvInterval": "1",
                            "PvRedundantInterposition": "false",
                            "NodesLimit": "100000",
                            "PvMode": "Quality" if failed else "Off",
                            "SearchParameterFile": str(settings_file),
                        }
                        commands = ["usi"] + [f"setoption name {key} value {value}" for key, value in options.items()]
                        commands += [
                            "isready",
                            "position sfen " + sfen,
                            f"go mate {GO_MATE_TIME_MS}" if mate else "go",
                            "wait",
                            "quit",
                        ]
                        env = {key: value for key, value in os.environ.items() if not key.startswith("KH_PV_")}
                        result = subprocess.run(
                            [str(ENGINE.resolve())],
                            input="\n".join(commands) + "\n",
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT,
                            text=True,
                            timeout=WAIT_TIMEOUT_SEC,
                            env=env,
                            check=True,
                        )
                        lines = result.stdout.splitlines()
                        marker = "pv construction incomplete;" if failed else "pv construction skipped:"
                        self.assertTrue(any(marker in line for line in lines), result.stdout)
                        if mate:
                            # go mate は MultiPV の設定を無視して1本だけ出す。
                            self.assertFalse(any(" multipv" in line for line in lines), result.stdout)
                            pairs = []
                        elif defense:
                            pairs = [
                                (first, second)
                                for first, second in zip(lines, lines[1:])
                                if " multipv 1 pv 9e8e" in first
                                and " score " not in first
                                and " score mate -2 upperbound multipv 2 pv 9e9f" in second
                            ]
                            self.assertTrue(pairs, result.stdout)
                            for field in (" nodes ", " time ", " depth ", " seldepth "):
                                self.assertIn(field, pairs[-1][0])
                        else:
                            pairs = []
                            for index, (first, second) in enumerate(zip(lines, lines[1:])):
                                # 同率の根候補R*7d/R*8eの先後は探索順で決まる。順序は問わず、2手が揃うことだけを見る。
                                first_score = re.search(
                                    r" score mate (\d+) lowerbound multipv 1 pv (R\*7d|R\*8e)(?: |$)", first
                                )
                                second_score = re.search(
                                    r" score mate (\d+) lowerbound multipv 2 pv (R\*7d|R\*8e)(?: |$)", second
                                )
                                if first_score and second_score and first_score.group(2) != second_score.group(2):
                                    pairs.append((index, (first_score.group(1), second_score.group(1))))
                            self.assertTrue(
                                any(
                                    before[1] == after[1]
                                    and any(marker in line for line in lines[before[0] + 2 : after[0]])
                                    for before, after in zip(pairs, pairs[1:])
                                ),
                                result.stdout,
                            )
                        if not (failed or mate or defense):
                            self.assertTrue({"bestmove R*7d", "bestmove R*8e"} & set(lines), result.stdout)
                            continue
                        if mate and not failed:
                            # PvMode=Off: 証明済みの初手だけを checkmate で返す。
                            self.assertTrue(
                                any(re.fullmatch(r"checkmate (9e8e|R\*7d|R\*8e)", line) for line in lines),
                                result.stdout,
                            )
                            continue
                        expected = (
                            "checkmate timeout"
                            if failed and mate
                            else ("bestmove resign" if failed else "bestmove 9e8e" if defense else "bestmove R*7d")
                        )
                        self.assertIn(expected, lines)

    def run_failed_pv_construction(self, settings):
        """手順構築を作業枠1 nodeで失敗させた `go mate` の標準出力の行を返す。"""
        settings_file = search_settings.write_settings_file(
            # 根の厳密探索の最短手順を採ると構築が走らないので、その読みを止める。
            {
                "diag_pv_work_limits": "pv_nodes=1",
                DISABLE_REPAIR_KEY: True,
                "root_retsq_line": False,
                **settings,
            }
        )
        commands = [
            "usi",
            "setoption name Threads value 1",
            "setoption name USI_Hash value 16",
            f"setoption name SearchParameterFile value {settings_file}",
            "isready",
            "position sfen " + CERTIFIED,
            f"go mate {GO_MATE_TIME_MS}",
            "wait",
            "quit",
        ]
        result = subprocess.run(
            [str(ENGINE.resolve())],
            input="\n".join(commands) + "\n",
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=WAIT_TIMEOUT_SEC,
            check=True,
        )
        return result.stdout.splitlines()

    def test_fail_safe_returns_complete_pv_when_construction_fails(self):
        lines = self.run_failed_pv_construction({"diag_debug_output": True})
        # 初回の構築が失敗すると、ConstructPv は fallback の手順を初期の完成 PV として受ける。
        # 作業枠 1 node では改善段が動かないので、その手順がそのまま fallback として返る。
        self.assertTrue(any("pv construction fallback seed:" in line for line in lines), lines)
        self.assertTrue(
            any("pv fail-safe fallback:" in line and "valid=1" in line and "source=seed" in line for line in lines),
            lines,
        )
        checkmate = [line for line in lines if line.startswith("checkmate ")]
        self.assertEqual(len(checkmate), 1, lines)
        self.assertGreater(len(checkmate[0].split()), 2, checkmate)
        quality = [match for line in lines if (match := PV_QUALITY.search(line))]
        self.assertEqual([(m["exit"], m["terminal"]) for m in quality], [("fail_safe", "strict")], lines)

    def test_repair_walk_completes_pv_when_construction_fails(self):
        lines = self.run_failed_pv_construction(
            {"diag_debug_output": True, search_settings.DISABLE_FAIL_SAFE_KEY: True, DISABLE_REPAIR_KEY: False}
        )
        # 修復で根が健全になれば、初回の構築が失敗しても、健全な証明をたどった手順が初期の完成 PV になる。
        self.assertTrue(
            any("pv construction fallback seed:" in line and "source=repair_walk" in line for line in lines), lines
        )
        self.assertFalse(any("pv construction incomplete;" in line for line in lines), lines)
        checkmate = [line for line in lines if line.startswith("checkmate ")]
        self.assertEqual(len(checkmate), 1, lines)
        self.assertGreater(len(checkmate[0].split()), 2, checkmate)
        # 最後の kh_pv_quality は、構築した手順を短くする根の PV 改善の結果を示す。
        quality = [match for line in lines if (match := PV_QUALITY.search(line))]
        self.assertEqual([m["terminal"] for m in quality], ["strict"], lines)

    def test_disabled_fail_safe_keeps_construction_failure(self):
        lines = self.run_failed_pv_construction(
            {"diag_debug_output": True, search_settings.DISABLE_FAIL_SAFE_KEY: True}
        )
        self.assertTrue(any("pv construction incomplete;" in line for line in lines), lines)
        self.assertFalse(any("pv fail-safe fallback" in line for line in lines), lines)
        self.assertIn("checkmate timeout", lines)

    def test_multipv_completed_search_keeps_final_response(self):
        positive = "9/9/9/9/4B4/5+R3/7+b1/7Sk/6S2 b r4g2s4n4l18p 1 moves 2h2g 1h2g B*4e 2g1g"
        negative = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1 moves R*8e"
        cases = (
            (positive, "1", "5e4d"),
            (negative, "-4", "9e8e R*8f 8e9e 4b5a"),
        )
        for sfen, score, pv in cases:
            for mate in (False, True):
                with self.subTest(sfen=sfen, mate=mate):
                    settings_file = search_settings.write_settings_file({"diag_debug_output": True})
                    options = {
                        "Threads": "1",
                        "USI_Hash": "16",
                        "MultiPV": "4",
                        "PvInterval": "1",
                        "NodesLimit": "1000000",
                        "SearchParameterFile": str(settings_file),
                    }
                    commands = ["usi"] + [f"setoption name {key} value {value}" for key, value in options.items()]
                    commands += [
                        "isready",
                        "position sfen " + sfen,
                        f"go mate {GO_MATE_TIME_MS}" if mate else "go",
                        "wait",
                        "quit",
                    ]
                    env = {key: value for key, value in os.environ.items() if not key.startswith("KH_PV_")}
                    result = subprocess.run(
                        [str(ENGINE.resolve())],
                        input="\n".join(commands) + "\n",
                        stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT,
                        text=True,
                        timeout=WAIT_TIMEOUT_SEC,
                        env=env,
                        check=True,
                    )
                    lines = result.stdout.splitlines()
                    if mate:
                        # go mate は MultiPV の設定を無視して1本だけ出す。
                        self.assertFalse(any(" multipv" in line for line in lines), result.stdout)
                        self.assertTrue(
                            any(line.endswith(f" score mate {score} pv {pv}") for line in lines), result.stdout
                        )
                    else:
                        first = next((line for line in reversed(lines) if " multipv 1 " in line), "")
                        self.assertTrue(first.endswith(f" score mate {score} multipv 1 pv {pv}"), result.stdout)
                        self.assertTrue(any(" multipv 2 " in line for line in lines), result.stdout)
                    expected = f"checkmate {pv}" if mate else f"bestmove {pv.split()[0]}"
                    self.assertIn(expected, lines)
                    if not mate:
                        self.assertIn(f"info score mate {score} pv {pv}", lines)

    def test_length_first_modes_keep_final_score_and_pv_in_usi(self):
        sfen = "9/5G2k/7R1/9/5B3/9/9/9/9 b N 1"
        expected_pvs = {
            False: ["2c3c+", "1b1a", "3c3a"],
            True: ["2c3c+", "1b1a", "3c3a"],
        }
        for enabled in (False, True):
            for mate in (False, True):
                with self.subTest(enabled=enabled, mate=mate):
                    settings_file = search_settings.write_settings_file(
                        {
                            "diag_debug_output": True,
                            "pv_length_first": enabled,
                            "root_retsq_line": False,
                        }
                    )
                    options = {
                        "Threads": "1",
                        "USI_Hash": "32",
                        "MultiPV": "1",
                        "PvInterval": "1",
                        "SearchParameterFile": str(settings_file),
                    }
                    commands = ["usi"] + [f"setoption name {key} value {value}" for key, value in options.items()]
                    commands += [
                        "isready",
                        "position sfen " + sfen,
                        f"go mate {GO_MATE_TIME_MS}" if mate else "go",
                        "wait",
                        "quit",
                    ]
                    env = {key: value for key, value in os.environ.items() if not key.startswith("KH_PV_")}
                    result = subprocess.run(
                        [str(ENGINE.resolve())],
                        input="\n".join(commands) + "\n",
                        stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT,
                        text=True,
                        timeout=WAIT_TIMEOUT_SEC,
                        env=env,
                        check=True,
                    )
                    lines = result.stdout.splitlines()
                    final = next((line for line in reversed(lines) if line.startswith("info score mate ")), None)
                    self.assertIsNotNone(final, result.stdout)
                    tokens = final.split()
                    pv_index = tokens.index("pv")
                    self.assertEqual(int(tokens[3]), len(tokens[pv_index + 1 :]))
                    self.assertEqual(tokens[pv_index + 1 :], expected_pvs[enabled])
                    result_prefix = "checkmate " if mate else "bestmove "
                    last = next((line for line in reversed(lines) if line.startswith(result_prefix)), None)
                    self.assertIsNotNone(last, result.stdout)
                    self.assertEqual(last.split()[1], tokens[pv_index + 1])
                    if mate:
                        self.assertEqual(last.split()[1:], expected_pvs[enabled])

    def test_root_disproof_and_node_stop_preserve_usi_results(self):
        cases = (
            ("3pkp3/3ppp3/9/9/9/9/9/9/K8 b 2N 1", "mate -9999"),
            ("4k4/4R4/9/9/9/9/9/9/K8 w - 1", "mate 9999"),
        )
        for sfen, score in cases:
            for stopped in (False, True):
                for mate in (False, True):
                    with self.subTest(score=score, stopped=stopped, mate=mate):
                        limit = 1 if stopped else 10000
                        settings_file = search_settings.write_settings_file({"diag_debug_output": True})
                        commands = [
                            "usi",
                            "setoption name Threads value 1",
                            "setoption name USI_Hash value 16",
                            "setoption name MultiPV value 1",
                            "setoption name PvInterval value 1",
                            f"setoption name SearchParameterFile value {settings_file}",
                            f"setoption name NodesLimit value {limit}",
                            "isready",
                            "position sfen " + sfen,
                            f"go mate {GO_MATE_TIME_MS}" if mate else "go",
                            "wait",
                            "quit",
                        ]
                        env = {key: value for key, value in os.environ.items() if not key.startswith("KH_PV_")}
                        result = subprocess.run(
                            [str(ENGINE.resolve())],
                            input="\n".join(commands) + "\n",
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT,
                            text=True,
                            timeout=WAIT_TIMEOUT_SEC,
                            env=env,
                            check=True,
                        )
                        lines = result.stdout.splitlines()
                        if stopped:
                            self.assertIn("checkmate timeout" if mate else "bestmove resign", lines)
                            self.assertFalse(any("score mate " in line for line in lines), result.stdout)
                        elif mate:
                            self.assertIn("checkmate nomate", lines)
                        else:
                            self.assertTrue(any(f"score {score}" in line for line in lines), result.stdout)

    def test_certified_terminal_rejects_fourfold_in_hidden_defense(self):
        options = {}
        safe = self.run_case(CAPTURE_HISTORY + CAPTURE_CYCLE + CAPTURE_TAIL, options)
        self.assertEqual(safe["result"], "checkmate 4c4a")
        repeated = self.run_case(CAPTURE_HISTORY + CAPTURE_CYCLE * 2 + CAPTURE_TAIL, options)
        self.assertEqual(repeated["result"], "checkmate timeout")
        # 5e4d の後の隠れた応手 G*3e は開始前の局面へ4回目に戻る。最終検証に落ちた 5e4d を除いて
        # 残りの手を探し直し、TT から読み直した別の手の長い証明ではなく最短の7手を返す。
        capture_tree = self.run_case(CAPTURE_TREE_HISTORY, options)
        self.assertEqual(capture_tree["result"], "checkmate 4f3g 1g1f 3g2g 1f1e 5e3c+ 1e1d 4e2c+")
        self.assert_pv_quality(capture_tree, terminal="strict")

    def test_normal_go_resigns_instead_of_unverified_move(self):
        repeated = CAPTURE_HISTORY + CAPTURE_CYCLE * 2 + CAPTURE_TAIL
        cases = (
            # 最終検証に落ちた 5e4d を除いて探し直す。
            (CAPTURE_TREE_HISTORY, {}, "bestmove 4f3g"),
            # 確かめられる手が無ければ投了する。MultiPV が2以上では探し直さないが、落ちた手は返さない。
            (repeated, {}, "bestmove resign"),
            (repeated, {"MultiPV": "2"}, "bestmove resign"),
            (repeated, {"PvMode": "Off"}, "bestmove 4c4a"),
        )
        for sfen, options, expected in cases:
            with self.subTest(options=options, expected=expected):
                options = {"Threads": "1", "USI_Hash": "16", **options}
                commands = ["usi"] + [f"setoption name {key} value {value}" for key, value in options.items()]
                commands += ["isready", "position sfen " + sfen, "go", "wait", "quit"]
                result = subprocess.run(
                    [str(ENGINE.resolve())],
                    input="\n".join(commands) + "\n",
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                    timeout=WAIT_TIMEOUT_SEC,
                    check=True,
                )
                self.assertIn(expected, result.stdout.splitlines(), result.stdout)

    def run_go_mate_with_stop(self, pv_mode, stop_after, attempts=20):
        """go mate を送り、stop_after を含む出力行を見てから stop を送る。None なら go の直後に送る。

        stop が届く前に証明が完了すると PvMode Off でも proven 通知が出てテスト前提が崩れる。
        その場合に限り再試行する。毎回競合した場合は失敗とする。
        """
        for _ in range(attempts):
            result = self.run_go_mate_with_stop_once(pv_mode, stop_after)
            if result is not None:
                return result
        self.fail(f"proof finished before stop in all {attempts} attempts")

    def run_go_mate_with_stop_once(self, pv_mode, stop_after):
        """競合（stop 前に証明完了）なら None を返す。"""
        proc = subprocess.Popen(
            [str(ENGINE.resolve())],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
        )
        lines = []
        out = queue.Queue()
        thread = threading.Thread(target=runner.enqueue_output, args=(proc, out), daemon=True)
        thread.start()
        try:
            runner.send(proc, "usi", lines)
            self.assertEqual(
                runner.read_until(out, lambda x: x == "usiok", runner.HANDSHAKE_TIMEOUT_SEC, lines), "usiok"
            )
            runner.send(proc, "setoption name Threads value 1", lines)
            runner.send(proc, "setoption name USI_Hash value 16", lines)
            runner.send(proc, f"setoption name PvMode value {pv_mode}", lines)
            runner.send(proc, "isready", lines)
            self.assertEqual(
                runner.read_until(out, lambda x: x == "readyok", runner.HANDSHAKE_TIMEOUT_SEC, lines), "readyok"
            )
            runner.send(
                proc,
                "position sfen l5+R1l/4kS3/p4pnpp/2Pppb3/6p1P/P2s5/NP2+nPPR1/2+bS2GK1/L6NL b 3GSP4p 93",
                lines,
            )
            runner.send(proc, f"go mate {GO_MATE_TIME_MS}", lines)
            if stop_after is None:
                runner.send(proc, "stop", lines)
                result = runner.read_until(out, lambda x: x.startswith("checkmate"), WAIT_TIMEOUT_SEC, lines)
            else:
                # 探索が先に終わって checkmate が出ていても、stop より前に結果が出ただけなので検証は成立する。
                first = runner.read_until(
                    out, lambda x: stop_after in x or x.startswith("checkmate"), WAIT_TIMEOUT_SEC, lines
                )
                if first.startswith("checkmate"):
                    result = first
                else:
                    runner.send(proc, "stop", lines)
                    result = runner.read_until(out, lambda x: x.startswith("checkmate"), WAIT_TIMEOUT_SEC, lines)
            if any("pv=root_only" in x or "pv=unavailable reason=disabled" in x for x in lines):
                if pv_mode == "Off" and stop_after is None:
                    return None
                self.fail("unexpected root_only/disabled proof notice")
            return result
        finally:
            if proc.poll() is None:
                runner.send(proc, "quit", [])
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            thread.join(timeout=5)
            proc.stdin.close()
            proc.stdout.close()

    def test_external_stop_is_not_proof_only(self):
        # 手順構築なしでは完成 PV がないため timeout になる。
        self.assertEqual(self.run_go_mate_with_stop("Off", None), "checkmate timeout")
        # 手順構築ありでは stop のタイミングにより timeout か完成 PV になる。未検証 PV は返らない。
        # stop の前に探索が終わると、stop なしと同じ3手を返す。初手は、根の返却則の読みで手順を採れば 3a5a、構築で
        # 作れば 3a4a になる。
        result = self.run_go_mate_with_stop("Quality", None)
        self.assertTrue(
            result in ("checkmate timeout", "checkmate 3a5a 5b6c G*7c", "checkmate 3a4a 5b6b G*7c")
            or result.startswith("checkmate G*5a "),
            result,
        )

    def test_external_stop_during_pv_construction_keeps_completed_pv(self):
        # 証明後の手順構築中に stop が届いても、完成済みの合法な PV を返す。
        result = self.run_go_mate_with_stop("Quality", "root pv improvement start")
        self.assertTrue(result.startswith("checkmate "), result)
        self.assertNotEqual(result, "checkmate timeout")

    def test_node_limit_is_not_proof_only(self):
        row = self.run_case(HISTORY, {"PvMode": "Off", "NodesLimit": "1"})
        self.assertEqual(row["result"], "checkmate timeout")
        self.assertFalse(row["proof_without_pv"])

    def test_go_nodes_overrides_option_only_for_current_search(self):
        for threads in (1, 4):
            for option, commands in (
                (
                    "0",
                    (
                        (HISTORY, f"go mate {GO_MATE_TIME_MS} nodes 1", "checkmate timeout"),
                        (HISTORY, f"go mate {GO_MATE_TIME_MS}", "checkmate R*7a"),
                    ),
                ),
                (
                    "1",
                    (
                        (HISTORY, f"go mate {GO_MATE_TIME_MS} nodes 100000", "checkmate R*7a"),
                        (CERTIFIED, f"go mate {GO_MATE_TIME_MS} nodes 0", "checkmate R*8e 9e8e R*8f 8e9e 4b5a"),
                        (
                            "1pG1B4/Gs+P6/pPl6/n2s5/3k5/nL4+r1b/1+p1p5/1S2+R4/2N6 b SP2gn2l11p 1 moves 5h5g 7c7d",
                            f"go mate {GO_MATE_TIME_MS}",
                            "checkmate timeout",
                        ),
                    ),
                ),
            ):
                with self.subTest(threads=threads, option=option):
                    proc = subprocess.Popen(
                        [str(ENGINE.resolve())],
                        stdin=subprocess.PIPE,
                        stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT,
                        text=True,
                        bufsize=1,
                    )
                    lines = []
                    out = queue.Queue()
                    thread = threading.Thread(target=runner.enqueue_output, args=(proc, out), daemon=True)
                    thread.start()
                    try:
                        runner.send(proc, "usi", lines)
                        self.assertEqual(
                            runner.read_until(out, lambda x: x == "usiok", runner.HANDSHAKE_TIMEOUT_SEC, lines), "usiok"
                        )
                        runner.send(proc, f"setoption name Threads value {threads}", lines)
                        runner.send(proc, "setoption name USI_Hash value 16", lines)
                        runner.send(proc, "setoption name NodesLimit value " + option, lines)
                        runner.send(proc, "isready", lines)
                        self.assertEqual(
                            runner.read_until(out, lambda x: x == "readyok", runner.HANDSHAKE_TIMEOUT_SEC, lines),
                            "readyok",
                        )
                        for sfen, command, expected in commands:
                            runner.send(proc, "position sfen " + sfen, lines)
                            runner.send(proc, command, lines)
                            result = runner.read_until(
                                out, lambda x: x.startswith("checkmate "), WAIT_TIMEOUT_SEC, lines
                            )
                            self.assertEqual(result, expected, "\n".join(lines))
                    finally:
                        if proc.poll() is None:
                            runner.send(proc, "quit", [])
                            try:
                                proc.wait(timeout=5)
                            except subprocess.TimeoutExpired:
                                proc.kill()
                                proc.wait()
                        thread.join(timeout=5)
                        proc.stdin.close()
                        proc.stdout.close()

    def test_go_nodes_external_stop_during_search(self):
        for threads in (1, 4):
            with self.subTest(threads=threads):
                proc = subprocess.Popen(
                    [str(ENGINE.resolve())],
                    stdin=subprocess.PIPE,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                    bufsize=1,
                )
                lines = []
                out = queue.Queue()
                thread = threading.Thread(target=runner.enqueue_output, args=(proc, out), daemon=True)
                thread.start()
                try:
                    runner.send(proc, "usi", lines)
                    self.assertEqual(
                        runner.read_until(out, lambda x: x == "usiok", runner.HANDSHAKE_TIMEOUT_SEC, lines), "usiok"
                    )
                    runner.send(proc, f"setoption name Threads value {threads}", lines)
                    runner.send(proc, "setoption name USI_Hash value 16", lines)
                    runner.send(proc, "setoption name PvInterval value 10", lines)
                    runner.send(proc, "isready", lines)
                    self.assertEqual(
                        runner.read_until(out, lambda x: x == "readyok", runner.HANDSHAKE_TIMEOUT_SEC, lines),
                        "readyok",
                    )
                    runner.send(
                        proc,
                        "position sfen 1pG1B4/Gs+P6/pPl6/n2s5/3k5/nL4+r1b/1+p1p5/1S2+R4/2N6 b SP2gn2l11p 1 moves 5h5g 7c7d",
                        lines,
                    )
                    runner.send(proc, f"go mate {GO_MATE_TIME_MS} nodes 1000000000", lines)
                    info = runner.read_until(
                        out, lambda x: x.startswith("info ") and " nodes " in x, WAIT_TIMEOUT_SEC, lines
                    )
                    self.assertIsNotNone(info, "\n".join(lines))
                    runner.send(proc, "stop", lines)
                    result = runner.read_until(out, lambda x: x.startswith("checkmate "), WAIT_TIMEOUT_SEC, lines)
                    self.assertEqual(result, "checkmate timeout", "\n".join(lines))
                finally:
                    if proc.poll() is None:
                        runner.send(proc, "quit", [])
                        try:
                            proc.wait(timeout=5)
                        except subprocess.TimeoutExpired:
                            proc.kill()
                            proc.wait()
                    thread.join(timeout=5)
                    proc.stdin.close()
                    proc.stdout.close()


if __name__ == "__main__":
    unittest.main()
