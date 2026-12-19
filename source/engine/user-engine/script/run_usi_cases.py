#!/usr/bin/env python3
"""Run shogi test cases against a USI engine and print JSONL results."""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import queue
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Iterable

import search_settings
from usi_process import (
    READYOK_MIN_TIMEOUT_SEC,
    USIOK_TIMEOUT_SEC,
    HelpFormatter,
    enqueue_output,
    last_info_value,
    normalize_sfen_line,
    option_value,
    parse_indices,
    read_until,
    read_yaml,
    send,
)

OUTPUT_SCHEMA_VERSION = 1
# --setting で渡した JSON キー。case の SearchParameterFile の内容より優先する。
RUNNER_SETTINGS: dict[str, Any] = {}

# Older test-resource suites include these options even for engines that removed them.
OPTIONAL_SUITE_OPTIONS = {
    "PostSearchCount": "unsigned",
    "GenerateAllLegalMoves": "check",
    "YozumePrintLevel": "unsigned",
}

OUTPUT_FIELDS = (
    {
        "name": "schema",
        "type": "string",
        "description": "Row schema marker: run_usi_cases.v1.",
    },
    {
        "name": "version",
        "type": "int",
        "description": "Schema version.",
    },
    {
        "name": "index",
        "type": "int",
        "description": "Zero-based case index after loading the full case file.",
    },
    {"name": "suite", "type": "string", "description": "Suite name."},
    {"name": "name", "type": "string", "description": "Case name."},
    {
        "name": "status",
        "type": "string",
        "description": "pass, fail, or timeout when --allow-timeout accepted checkmate timeout.",
    },
    {
        "name": "reasons",
        "type": "array<string>",
        "description": "Failure reason codes such as not_checkmate, too_short, or result_timeout.",
    },
    {"name": "requested_options", "type": "object", "description": "Requested suite and command-line options."},
    {"name": "sent_options", "type": "object", "description": "Validated options sent to the engine; not read back."},
    {"name": "skipped_options", "type": "object", "description": "Unsupported optional suite options and values."},
    {"name": "option_errors", "type": "array<string>", "description": "Option validation and engine errors."},
    {
        "name": "elapsed_ms",
        "type": "int",
        "description": "Wall-clock milliseconds for the case.",
    },
    {
        "name": "nodes",
        "type": "int|null",
        "description": "Last reported USI info nodes value.",
    },
    {
        "name": "hashfull",
        "type": "int|null",
        "description": "Last reported USI info hashfull value.",
    },
    {
        "name": "tt_gc_pressure_count",
        "type": "int",
        "description": "Number of tt gc pressure info strings.",
    },
    {
        "name": "root_shorter_query_start_count",
        "type": "int",
        "description": "Number of root shorter proof query start messages.",
    },
    {
        "name": "root_shorter_query_starts",
        "type": "array<string>",
        "description": "Last root shorter proof query start messages.",
    },
    {
        "name": "pv_rejection_count",
        "type": "int",
        "description": "Number of PV rejection messages.",
    },
    {
        "name": "pv_rejections",
        "type": "array<string>",
        "description": "Last PV rejection messages.",
    },
    {
        "name": "pv_acceptance_count",
        "type": "int",
        "description": "Number of PV acceptance messages.",
    },
    {
        "name": "pv_acceptances",
        "type": "array<string>",
        "description": "Last PV acceptance messages.",
    },
    {
        "name": "pre_pv_proofs",
        "type": "array<string>",
        "description": "Last messages of the shorter proof search before PV construction.",
    },
    {
        "name": "pv_construction_start_count",
        "type": "int",
        "description": "Number of PV construction start messages.",
    },
    {
        "name": "pv_construction_starts",
        "type": "array<string>",
        "description": "Last PV construction start messages.",
    },
    {
        "name": "pv_construction_result_count",
        "type": "int",
        "description": "Number of PV construction result messages.",
    },
    {
        "name": "pv_construction_results",
        "type": "array<string>",
        "description": "Last PV construction result messages.",
    },
    {
        "name": "pv_validation_failure_count",
        "type": "int",
        "description": "Number of PV validation failed messages.",
    },
    {
        "name": "pv_validation_failures",
        "type": "array<string>",
        "description": "Last PV validation failed messages.",
    },
    {
        "name": "resolve_mate_stall_count",
        "type": "int",
        "description": "Number of resolve-mate stall diagnostic messages.",
    },
    {
        "name": "resolve_mate_stalls",
        "type": "array<string>",
        "description": "Last resolve-mate stall diagnostic messages.",
    },
    {
        "name": "resolve_mate_query_count",
        "type": "int",
        "description": "Number of resolve-mate query diagnostic messages.",
    },
    {
        "name": "resolve_mate_queries",
        "type": "array<string>",
        "description": "Last resolve-mate query diagnostic messages.",
    },
    {
        "name": "resolve_mate_progress_count",
        "type": "int",
        "description": "Number of resolve-mate long-query progress messages.",
    },
    {
        "name": "resolve_mate_progresses",
        "type": "array<string>",
        "description": "Last resolve-mate long-query progress messages.",
    },
    {
        "name": "resolve_mate_fail_count",
        "type": "int",
        "description": "Number of resolve-mate final failure diagnostic messages.",
    },
    {
        "name": "resolve_mate_fails",
        "type": "array<string>",
        "description": "Last resolve-mate final failure diagnostic messages.",
    },
    {
        "name": "tt_gc_used_after_permille",
        "type": "int|null",
        "description": "Last used_after_permille from tt gc pressure messages.",
    },
    {
        "name": "tt_gc_pressure_streak",
        "type": "int|null",
        "description": "Last pressure_streak from tt gc pressure messages.",
    },
    {
        "name": "result",
        "type": "string|null",
        "description": "Raw final USI result line, usually checkmate ... or bestmove ...",
    },
    {
        "name": "go",
        "type": "string",
        "description": "USI go kind sent for the case: mate or byoyomi.",
    },
    {
        "name": "pv",
        "type": "string|null",
        "description": "go byoyomi only: moves of the last multipv 1 info line (the last pv line when MultiPV=1).",
    },
    {
        "name": "engine_returncode",
        "type": "int|null",
        "description": "Engine process return code observed before result handling, or null if still running.",
    },
    {
        "name": "mate_len",
        "type": "int|null",
        "description": (
            "Number of moves after checkmate, excluding timeout and nomate. "
            "go byoyomi: number of pv moves when its score is mate with that length."
        ),
    },
    {
        "name": "proof_without_pv",
        "type": "bool",
        "description": "The engine reported a proven root while final PV construction was disabled and returned only the root move.",
    },
    {
        "name": "proof_nodes",
        "type": "int|null",
        "description": "Node count when the disabled-construction root proof was reported.",
    },
    {
        "name": "proof_elapsed_ms",
        "type": "int|null",
        "description": "Engine time in milliseconds when the root proof was reported, before final verification.",
    },
    {
        "name": "pv_quality",
        "type": "list[string]",
        "description": "kh_pv_quality info string messages (exit, repair_budget_hit, unused, terminal) emitted with the final result.",
    },
    {
        "name": "log_path",
        "type": "string|null",
        "description": "Full USI transcript path when --log-dir is specified.",
    },
    {"name": "sfen", "type": "string", "description": "Root SFEN passed to USI."},
)

CASE_LIST_FIELDS = (
    {
        "name": "schema",
        "type": "string",
        "description": "Row schema marker: run_usi_cases.list_cases.v1.",
    },
    {
        "name": "version",
        "type": "int",
        "description": "Schema version.",
    },
    {
        "name": "index",
        "type": "int",
        "description": "Zero-based case index after loading the full case file.",
    },
    {"name": "suite", "type": "string", "description": "Suite name."},
    {"name": "name", "type": "string", "description": "Case name."},
    {
        "name": "expected",
        "type": "object",
        "description": "Normalized expected result rules used by the judge.",
    },
    {
        "name": "engine_opts",
        "type": "object",
        "description": "USI options from the case file before CLI overrides.",
    },
    {
        "name": "effective_options",
        "type": "object",
        "description": "USI options after applying CLI overrides.",
    },
    {
        "name": "time_limit",
        "type": "int|null",
        "description": "Case-level go time limit in milliseconds.",
    },
    {
        "name": "go",
        "type": "string",
        "description": "USI go kind: mate or byoyomi.",
    },
    {
        "name": "mate_time_ms",
        "type": "int",
        "description": "Effective go mate or go byoyomi time in milliseconds.",
    },
    {"name": "sfen", "type": "string", "description": "Root SFEN."},
)
INPUT_FORMATS = {
    "plain_sfen": {
        "suffix": ".sfen",
        "description": (
            "One SFEN per line. Empty lines and lines starting with # are ignored; "
            "'position sfen ' and trailing ' moves ...' are stripped."
        ),
        "default_expected": {"result": "proven"},
    },
    "source_cases_yaml": {
        "top_level_key": "cases",
        "description": (
            "List of source-backed suites. Each source can select many SFEN lines from an inline list or file path."
        ),
        "suite_fields": {
            "name": "Suite name used as the output suite and case name prefix.",
            "source": "Object with inline or path.",
            "select": "Optional object with skip, take, and stride.",
            "expected": ("Optional expected result object. limit.per_problem.time_ms becomes the case time_limit."),
            "engine_profile": "Optional local label for human cataloging.",
        },
        "source_fields": {
            "inline": "Optional list of SFEN strings.",
            "path": "Optional path resolved relative to the YAML file directory.",
        },
        "select_fields": {
            "skip": "Number of normalized SFEN lines to skip.",
            "take": "Maximum normalized SFEN lines to take.",
            "stride": "Take every Nth normalized SFEN line after skip.",
        },
    },
    "suite_yaml": {
        "top_level_key": "<suite_name>",
        "description": (
            "Map from suite name to a suite object with tests. This is the "
            "preferred shape for small hand-written suites."
        ),
        "suite_fields": {
            "description": "Optional human-readable suite purpose.",
            "time_limit": "Optional default go time in milliseconds.",
            "go": "Optional default go kind: mate (default) or byoyomi.",
            "engine_opts": "Optional default USI options for all tests.",
            "tests": "List of test case objects.",
        },
        "test_fields": {
            "name": "Optional case name. Defaults to <suite_name>#<index>.",
            "sfen": "Root SFEN.",
            "result": "Expected final result, such as proven or timeout.",
            "nomate": "Boolean shortcut for result=disproven.",
            "min_mate_len": "Optional lower bound for checkmate move count.",
            "max_mate_len": "Optional upper bound for checkmate move count.",
            "mate_len": "Optional exact checkmate move count (fails with wrong_len unless equal).",
            "construction_max_mate_len": (
                "Optional upper bound used only with --construction-margin, for a known gap of the normal PV construction."
            ),
            "engine_opts": "Optional per-test USI option overrides.",
            "time_limit": "Optional per-test go time in milliseconds.",
            "go": (
                "Optional go kind: mate (default) or byoyomi. go mate forces MultiPV=1; byoyomi honors MultiPV "
                "and judges bestmove and the multipv 1 line (result proven or final only)."
            ),
        },
        "default_expected": {"result": "final"},
    },
}
INPUT_OPTIONS = {
    "case_file": {
        "argument": "case_file",
        "description": "YAML suite or plain .sfen case file.",
    },
    "execution": {
        "engine": {"option": "--engine", "short": "-e", "default": "source/kh-usi-engine"},
    },
    "selection": {
        "indices": {"option": "--indices"},
        "max_cases": {"option": "--max-cases"},
    },
    "runner_options": {
        "timeout_sec": {"option": "--timeout-sec", "default": 30.0},
        "mate_time_ms": {
            "option": "--mate-time-ms",
            "default": "case time_limit or 7200000",
        },
        "threads": {"option": "--threads", "required": True},
        "jobs": {"option": "--jobs", "default": 1},
        "hash": {"option": "--hash"},
        "nodes_limit": {"option": "--nodes-limit"},
        "pv_interval": {"option": "--pv-interval"},
        "allow_timeout": {"option": "--allow-timeout"},
        "reuse_process": {"option": "--reuse-process"},
        "send_usinewgame": {"option": "--send-usinewgame"},
        "log_dir": {"option": "--log-dir"},
        "option": {"option": "--option", "repeatable": True},
        "setting": {"option": "--setting", "repeatable": True},
        "construction_margin": {"option": "--construction-margin"},
    },
    "metadata_options": {
        "list_cases": {"option": "--list-cases"},
    },
}


def output_schema() -> dict[str, Any]:
    return {
        "schema": "run_usi_cases_output",
        "version": OUTPUT_SCHEMA_VERSION,
        "stdout": {
            "format": "jsonl",
            "row": {"fields": list(OUTPUT_FIELDS)},
        },
        "list_cases_stdout": {
            "format": "jsonl",
            "row": {"fields": list(CASE_LIST_FIELDS)},
        },
        "input_formats": INPUT_FORMATS,
        "input_options": INPUT_OPTIONS,
        "stderr": {
            "format": "json",
            "summary_schema": "run_usi_cases_summary",
            "row": {
                "schema": "run_usi_cases_summary",
                "version": OUTPUT_SCHEMA_VERSION,
                "summary": {
                    "total": "int",
                    "failures": "int",
                },
            },
        },
        "exit_codes": {
            "0": "No failed cases, or metadata mode completed.",
            "1": "One or more selected cases had status=fail.",
            "2": "Command-line usage error from argparse, an invalid case file (unknown key or result), or no selected cases.",
        },
    }


def safe_log_name_part(value: str) -> str:
    return re.sub(r"[^0-9A-Za-z_.-]+", "_", value).strip("_") or "case"


def write_case_log(log_dir: Path | None, index: int, case: dict[str, Any], lines: list[str]) -> str | None:
    if log_dir is None:
        return None

    log_dir.mkdir(parents=True, exist_ok=True)
    suite = safe_log_name_part(case["suite"])[:48]
    name = safe_log_name_part(case["name"])[:80]
    path = log_dir / f"{index:04d}_{suite}_{name}.usi.log"
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return str(path)


def load_plain_sfen_cases(case_file: Path) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    cases = []
    for line in case_file.read_text(encoding="utf-8").splitlines():
        sfen = normalize_sfen_line(line)
        if sfen is None:
            continue
        cases.append(
            {
                "suite": case_file.stem,
                "name": f"{case_file.stem}#{len(cases)}",
                "sfen": sfen,
                "expected": {"result": "proven"},
                "engine_opts": {},
                "time_limit": None,
                "go": "mate",
            }
        )
    return {}, cases


def selected_sfens(lines: Iterable[str], select: dict[str, Any]) -> list[str]:
    skip = int(select.get("skip", 0))
    take_value = select.get("take")
    take = None if take_value is None else int(take_value)
    stride = int(select.get("stride", 1))
    if skip < 0:
        raise ValueError("select.skip must be non-negative")
    if take is not None and take < 0:
        raise ValueError("select.take must be non-negative")
    if stride <= 0:
        raise ValueError("select.stride must be positive")

    sfens = []
    normalized_index = 0
    for line in lines:
        sfen = normalize_sfen_line(line)
        if sfen is None:
            continue
        if normalized_index >= skip and (normalized_index - skip) % stride == 0:
            sfens.append(sfen)
            if take is not None and len(sfens) >= take:
                break
        normalized_index += 1
    return sfens


def load_source_sfens(
    case_file: Path,
    source: dict[str, Any],
    select: dict[str, Any] | None = None,
) -> list[str]:
    select = select or {}
    if source.get("inline") is not None:
        return selected_sfens(source["inline"], select)
    if source.get("path") is not None:
        source_path = case_file.parent / source["path"]
        with source_path.open(encoding="utf-8") as source_file:
            return selected_sfens(source_file, select)
    raise ValueError("case source must have inline or path")


RESULT_VALUES = frozenset({"proven", "final", "disproven", "timeout"})
GO_VALUES = frozenset({"mate", "byoyomi"})
# 通常 go の応答は bestmove と info の手順だけで、不詰や時間切れを表す行が無い。
BYOYOMI_RESULT_VALUES = frozenset({"proven", "final"})
EXPECTED_KEYS = frozenset(
    {
        "result",
        "min_mate_len",
        "max_mate_len",
        "mate_len",
        "pv_prefix",
        "forbidden_pv_moves",
        "exit",
        "construction_max_mate_len",
    }
)
TEST_KEYS = EXPECTED_KEYS | {"name", "sfen", "nomate", "engine_opts", "time_limit", "description", "go"}
SUITE_KEYS = frozenset({"tests", "engine_opts", "time_limit", "description", "go"})
COMPARISON_EXPECTED_KEYS = EXPECTED_KEYS | {"limit"}


def check_known_keys(where: str, keys: Any, known: frozenset[str]) -> None:
    unknown = sorted(str(key) for key in keys if key not in known)
    if unknown:
        raise ValueError(f"{where}: unknown key(s) {', '.join(unknown)}")


def check_expected(where: str, expected: dict[str, Any]) -> None:
    result = expected.get("result")
    if result is not None and result not in RESULT_VALUES:
        raise ValueError(f"{where}: unknown result {result!r} (allowed: {', '.join(sorted(RESULT_VALUES))})")
    exit_value = expected.get("exit")
    if exit_value is not None:
        names = [exit_value] if isinstance(exit_value, str) else exit_value
        if not isinstance(names, list) or not names or not all(isinstance(n, str) and n for n in names):
            raise ValueError(f"{where}: exit must be a string or a non-empty list of strings")


def check_go(where: str, go: Any, expected: dict[str, Any]) -> None:
    if go not in GO_VALUES:
        raise ValueError(f"{where}: unknown go {go!r} (allowed: {', '.join(sorted(GO_VALUES))})")
    if go == "byoyomi" and expected.get("result", "final") not in BYOYOMI_RESULT_VALUES:
        raise ValueError(f"{where}: go byoyomi supports result {', '.join(sorted(BYOYOMI_RESULT_VALUES))} only")


def load_cases(case_file: Path) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    if case_file.suffix == ".sfen":
        return load_plain_sfen_cases(case_file)

    data = read_yaml(case_file)
    if "cases" in data:
        cases: list[dict[str, Any]] = []
        for suite in data["cases"]:
            expected = suite.get("expected") or {}
            where = f"{case_file}: suite {suite.get('name')!r}"
            check_known_keys(where, expected, COMPARISON_EXPECTED_KEYS)
            check_expected(where, expected)
            sfens = load_source_sfens(
                case_file,
                suite["source"],
                suite.get("select"),
            )
            for i, sfen in enumerate(sfens):
                cases.append(
                    {
                        "suite": suite["name"],
                        "name": f"{suite['name']}#{i}",
                        "sfen": sfen,
                        "expected": expected,
                        "engine_opts": {},
                        "time_limit": expected.get("limit", {}).get("per_problem", {}).get("time_ms"),
                        "go": "mate",
                    }
                )
        return {}, cases

    cases = []
    for suite_name, suite in data.items():
        suite_case_count = 0
        check_known_keys(f"{case_file}: suite {suite_name!r}", suite, SUITE_KEYS)
        for test in suite.get("tests", []):
            where = f"{case_file}: {suite_name}#{suite_case_count}"
            check_known_keys(where, test, TEST_KEYS)
            expected = {}
            if test.get("nomate"):
                expected["result"] = "disproven"
            if "result" in test:
                expected["result"] = test["result"]
            if "min_mate_len" in test:
                expected["min_mate_len"] = test["min_mate_len"]
            if "max_mate_len" in test:
                expected["max_mate_len"] = test["max_mate_len"]
            if "mate_len" in test:
                expected["mate_len"] = test["mate_len"]
            if "pv_prefix" in test:
                expected["pv_prefix"] = test["pv_prefix"]
            if "forbidden_pv_moves" in test:
                expected["forbidden_pv_moves"] = test["forbidden_pv_moves"]
            if "exit" in test:
                expected["exit"] = test["exit"]
            if "construction_max_mate_len" in test:
                expected["construction_max_mate_len"] = test["construction_max_mate_len"]
            check_expected(where, expected)
            if not expected:
                expected["result"] = "final"
            go = test.get("go", suite.get("go", "mate"))
            check_go(where, go, expected)
            cases.append(
                {
                    "suite": suite_name,
                    "name": test.get("name", f"{suite_name}#{suite_case_count}"),
                    "sfen": test["sfen"],
                    "expected": expected,
                    "engine_opts": {
                        **suite.get("engine_opts", {}),
                        **test.get("engine_opts", {}),
                    },
                    "time_limit": test.get("time_limit", suite.get("time_limit")),
                    "go": go,
                }
            )
            suite_case_count += 1
    return {}, cases


def option_overrides(args: argparse.Namespace) -> dict[str, str]:
    opts: dict[str, str] = {}
    if args.threads is not None:
        opts["Threads"] = str(args.threads)
    if args.hash is not None:
        opts["USI_Hash"] = str(args.hash)
    if args.nodes_limit is not None:
        opts["NodesLimit"] = str(args.nodes_limit)
    if args.pv_interval is not None:
        opts["PvInterval"] = str(args.pv_interval)
    for option in args.option:
        if "=" not in option or not option.split("=", 1)[0].strip():
            raise ValueError("--option requires NAME=VALUE")
        name, value = option.split("=", 1)
        opts[name] = value
    return opts


def parse_settings(items: list[str]) -> dict[str, Any]:
    settings: dict[str, Any] = {}
    for item in items:
        key, sep, value = item.partition("=")
        if not sep or not key.strip():
            raise ValueError("--setting requires KEY=JSON_VALUE")
        try:
            settings[key.strip()] = json.loads(value)
        except json.JSONDecodeError as exc:
            raise ValueError(f"--setting {key}: value is not JSON: {value!r}") from exc
    return settings


def drain_available_output(
    out: queue.Queue[str | None],
    lines: list[str],
    *,
    timeout_sec: float = 0.0,
) -> None:
    if timeout_sec <= 0:
        while True:
            try:
                line = out.get_nowait()
            except queue.Empty:
                return
            if line is None:
                return
            lines.append(line)

    deadline = time.monotonic() + timeout_sec
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return
        try:
            line = out.get(timeout=min(remaining, 0.01))
        except queue.Empty:
            return
        if line is None:
            return
        lines.append(line)


def parse_mate_len(result: str | None) -> int | None:
    if result is None or not result.startswith("checkmate "):
        return None
    words = result.split()
    if len(words) <= 1 or not all(
        re.fullmatch(r"(?:[1-9][a-i][1-9][a-i]\+?|[PLNSGBR]\*[1-9][a-i])", move) for move in words[1:]
    ):
        return None
    return len(words) - 1


def extract_info_string(line: str) -> str | None:
    if not line.startswith("info "):
        return None
    marker = " string "
    if marker not in line:
        return None
    return line.split(marker, 1)[1]


def info_string_count(lines: list[str], marker: str) -> int:
    return sum(1 for line in lines if (message := extract_info_string(line)) is not None and marker in message)


def info_string_messages(lines: list[str], marker: str, *, limit: int = 5) -> list[str]:
    messages = [message for line in lines if (message := extract_info_string(line)) is not None and marker in message]
    return messages[-limit:]


def pv_rejection_messages(lines: list[str], *, limit: int = 5) -> list[str]:
    messages = [
        message
        for line in lines
        if (message := extract_info_string(line)) is not None and message.startswith("pv ") and " rejected" in message
    ]
    return messages[-limit:]


def pv_acceptance_messages(lines: list[str], *, limit: int = 5) -> list[str]:
    messages = [
        message
        for line in lines
        if (message := extract_info_string(line)) is not None and message.startswith("pv ") and " accepted" in message
    ]
    return messages[-limit:]


def last_info_string_key_value(lines: list[str], marker: str, key: str) -> int | None:
    token_prefix = f"{key}="
    value = None
    for line in lines:
        message = extract_info_string(line)
        if message is None or marker not in message:
            continue
        for token in message.replace(",", " ").split():
            if not token.startswith(token_prefix):
                continue
            try:
                value = int(token.removeprefix(token_prefix))
            except ValueError:
                pass
    return value


def pv_move_reasons(result: str | None, mate_len: int | None, expected: dict[str, Any]) -> list[str]:
    """PV の手順の検査。pv_prefix は PV の先頭一致、forbidden_pv_moves は after の直後に move を含まない検査。

    pv_prefix / after は空白区切りの USI 手の文字列。PV が after より短ければ禁止手は現れないので通る。
    """
    pv_prefix = expected.get("pv_prefix")
    forbidden = expected.get("forbidden_pv_moves") or []
    if pv_prefix is None and not forbidden:
        return []
    pv = result.split()[1:] if result is not None and result.startswith("checkmate ") and mate_len is not None else []
    reasons: list[str] = []
    if pv_prefix is not None and pv[: len(pv_prefix.split())] != pv_prefix.split():
        reasons.append("pv_prefix_mismatch")
    for item in forbidden:
        after = str(item.get("after", "")).split()
        if pv[: len(after)] == after and len(pv) > len(after) and pv[len(after)] == item["move"]:
            reasons.append("forbidden_pv_move")
            break
    return reasons


def byoyomi_pv(lines: list[str]) -> tuple[list[str], int | None]:
    """go byoyomi の判定に使う手順と詰み手数を返す。

    MultiPV>1 では最後の multipv 1 の行、MultiPV=1 では multipv の無い最後の行を使う。
    詰み手数は score mate N（上下界でない）が手順の手数と一致するときだけ返す。
    """
    chosen: tuple[list[str], int | None] | None = None
    fallback: tuple[list[str], int | None] | None = None
    for line in lines:
        if not line.startswith("info ") or extract_info_string(line) is not None:
            continue
        words = line.split()
        if "pv" not in words:
            continue
        pv = words[words.index("pv") + 1 :]
        mate = None
        if "score" in words:
            at = words.index("score")
            bound = at + 3 < len(words) and words[at + 3] in ("lowerbound", "upperbound")
            if words[at + 1 : at + 2] == ["mate"] and at + 2 < len(words) and not bound:
                mate = int(words[at + 2]) if re.fullmatch(r"\+?\d+", words[at + 2]) else None
        mate_len = len(pv) if mate is not None and mate == len(pv) and pv else None
        if "multipv" not in words:
            fallback = (pv, mate_len)
        elif words[words.index("multipv") + 1 :][:1] == ["1"]:
            chosen = (pv, mate_len)
    return chosen or fallback or ([], None)


def pv_quality_field(pv_quality: list[str], key: str) -> str | None:
    """最後の kh_pv_quality 行から key= の値を取る。行が無ければ None。"""
    for message in reversed(pv_quality):
        match = re.search(rf"\b{key}=(\S+)", message)
        if match:
            return match.group(1)
    return None


def pv_exit_reason(pv_quality: list[str]) -> str | None:
    return pv_quality_field(pv_quality, "exit")


def relax_for_construction(expected: dict[str, Any], margin: int) -> dict[str, Any]:
    """通常の手順構築向けに期待値を緩める。

    手数の上限を margin 手だけ広げ、経路に依存する exit・pv_prefix・forbidden_pv_moves を外し、
    origin=fallback を禁じる。期待手数は根の返却則の読みが返す最短なので、下限は課さない。
    construction_max_mate_len は既知の構築の差で、margin より優先する。
    """
    path_keys = {"mate_len", "exit", "pv_prefix", "forbidden_pv_moves", "construction_max_mate_len"}
    relaxed = {k: v for k, v in expected.items() if k not in path_keys}
    bound = expected.get("mate_len", expected.get("max_mate_len"))
    if "construction_max_mate_len" in expected:
        relaxed["max_mate_len"] = expected["construction_max_mate_len"]
    elif bound is not None:
        relaxed["max_mate_len"] = bound + margin
    relaxed["no_fallback_origin"] = True
    return relaxed


def judge(
    result: str | None,
    mate_len: int | None,
    expected: dict[str, Any],
    allow_timeout: bool,
    pv_exit: str | None = None,
    pv_origin: str | None = None,
) -> tuple[str, list[str]]:
    reasons: list[str] = []
    expected_result = expected.get("result", "proven")
    if expected_result not in RESULT_VALUES:
        reasons.append("unknown_expected_result")
    expected_exit = expected.get("exit")
    if expected_exit is not None:
        allowed = [expected_exit] if isinstance(expected_exit, str) else list(expected_exit)
        if pv_exit not in allowed:
            reasons.append("pv_exit_mismatch")
    if expected_result == "final" and (
        result is None
        or not result.startswith("checkmate ")
        or result in {"checkmate timeout", "checkmate notimplemented"}
    ):
        reasons.append("not_final")
    if expected_result == "proven" and (result is None or not result.startswith("checkmate ") or mate_len is None):
        reasons.append("not_checkmate")
    if expected_result == "disproven" and result != "checkmate nomate":
        reasons.append("not_nomate")
    if expected_result == "timeout" and result != "checkmate timeout":
        reasons.append("not_timeout")
    min_mate_len = expected.get("min_mate_len")
    if mate_len is not None and mate_len <= 1 and min_mate_len is not None and min_mate_len > 1:
        reasons.append("root_only")
    if min_mate_len is not None and (mate_len is None or mate_len < min_mate_len):
        reasons.append("too_short")
    max_mate_len = expected.get("max_mate_len")
    if max_mate_len is not None and mate_len is not None and mate_len > max_mate_len:
        reasons.append("too_long")
    exact_mate_len = expected.get("mate_len")
    if exact_mate_len is not None and mate_len != exact_mate_len:
        reasons.append("wrong_len")
    reasons.extend(pv_move_reasons(result, mate_len, expected))
    if expected.get("no_fallback_origin") and pv_origin == "fallback":
        reasons.append("fallback_origin")
    # --allow-timeout は期待値の検査を飛ばさない。検査を通った timeout だけを timeout として数える。
    if not reasons and allow_timeout and result == "checkmate timeout":
        return "timeout", reasons
    return ("pass" if not reasons else "fail"), reasons


def run_case(
    engine: Path,
    case: dict[str, Any],
    index: int,
    opts: dict[str, str],
    timeout_sec: float,
    mate_time_ms: int,
    allow_timeout: bool,
    send_usinewgame: bool,
    log_dir: Path | None,
) -> dict[str, Any]:
    start = time.monotonic()
    # search_settings の既定の置き場は同じ内容を同じパスへ書き直すため、--jobs では別の engine が切り詰め中のファイルを読みうる。
    settings_dir = tempfile.TemporaryDirectory(prefix="kh-search-settings-")
    proc = subprocess.Popen(
        [str(engine)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    )
    reader = None
    try:
        out: queue.Queue[str | None] = queue.Queue()
        reader = threading.Thread(target=enqueue_output, args=(proc, out), daemon=True)
        reader.start()
        init_lines: list[str] = []
        usiok = initialize_usi(proc, out, init_lines)
        case_result = run_case_in_process(
            proc,
            out,
            case,
            index,
            opts,
            timeout_sec,
            mate_time_ms,
            allow_timeout,
            send_usinewgame,
            start,
            usiok is not None,
            log_dir,
            init_lines,
            settings_dir=Path(settings_dir.name),
        )
        send(proc, "quit", [])
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        if reader is not None and reader.ident is not None:
            reader.join(timeout=5.0)
        if proc.stdin is not None:
            try:
                proc.stdin.close()
            except (BrokenPipeError, OSError):
                pass
        if proc.stdout is not None and (reader is None or not reader.is_alive()):
            proc.stdout.close()
        settings_dir.cleanup()

    return case_result


def initialize_usi(
    proc: subprocess.Popen[str],
    out: queue.Queue[str | None],
    lines: list[str],
) -> str | None:
    send(proc, "usi", lines)
    return read_until(out, lambda line: line == "usiok", USIOK_TIMEOUT_SEC, lines)


def engine_errors(lines: list[str]) -> list[str]:
    pattern = r"^(?:info string\s+)?(?:error(?:!|:|\b)|no such option\b|unknown option\b|invalid option\b)"
    # 旧名（廃止予定のUSIオプション・環境変数）の使用を知らせる警告も、設定が意図と違うまま走らないよう失敗にする。
    return [
        line for line in lines if re.match(pattern, line, re.IGNORECASE) or search_settings.is_deprecation_warning(line)
    ]


def option_declarations(lines: list[str]) -> dict[str, tuple[str, str]]:
    declarations = {}
    for line in lines:
        match = re.fullmatch(r"option name (.+?) type (\S+)(?: (.*))?", line)
        if match:
            name, kind, rest = match.groups()
            if name in declarations:
                declarations[name] = ("duplicate", "")
            else:
                declarations[name] = (kind, rest or "")
    return declarations


def option_validation_error(kind: str, declaration: str, value: str) -> str | None:
    if "\n" in value or "\r" in value:
        return "multiline value"
    if kind == "check":
        return None if value in ("true", "false") else "expected true or false"
    if kind == "spin":
        minimum = re.search(r"(?:^| )min (-?\d+)(?: |$)", declaration)
        maximum = re.search(r"(?:^| )max (-?\d+)(?: |$)", declaration)
        if not minimum or not maximum or not re.fullmatch(r"-?\d+", value):
            return "invalid spin value or bounds"
        try:
            return None if int(minimum[1]) <= int(value) <= int(maximum[1]) else "outside spin bounds"
        except ValueError:
            return "invalid spin value or bounds"
    if kind == "combo":
        choices = re.findall(r"(?:^| )var (.*?)(?= (?:var|default|min|max) |$)", declaration)
        return None if choices and value in choices else "not a declared combo value"
    if kind == "string":
        return None
    if kind == "button":
        return None if value == "" else "button requires empty value"
    return "unknown or duplicate option type"


def configure_engine(
    proc: subprocess.Popen[str],
    out: queue.Queue[str | None],
    suite_options: dict[str, Any],
    overrides: dict[str, str],
    lines: list[str],
    settings_dir: Path | None = None,
) -> dict[str, Any]:
    declarations = option_declarations(lines)
    options = {name: option_value(value) for name, value in {**suite_options, **overrides}.items()}
    if search_settings.SEARCH_PARAMETER_FILE in declarations:
        # 診断系の旧USIオプションはSearchParameterFileのJSONへ変換する。既定では詳細なinfo stringを出す。
        options = search_settings.apply_to_options(
            options, directory=settings_dir, defaults={**search_settings.RUNNER_DEFAULTS, **RUNNER_SETTINGS}
        )
    report: dict[str, Any] = {"requested": dict(options), "applied": {}, "skipped": {}, "errors": engine_errors(lines)}
    settings_file = options.get(search_settings.SEARCH_PARAMETER_FILE)
    if settings_file and Path(settings_file).is_file():
        # 設定ファイルは一時ディレクトリに置くため、再現できるよう内容を報告へ残す。
        report["search_parameter_file_content"] = json.loads(Path(settings_file).read_text(encoding="utf-8"))
    for name, value in options.items():
        if name not in declarations:
            if name in OPTIONAL_SUITE_OPTIONS and name in suite_options and name not in overrides:
                kind = OPTIONAL_SUITE_OPTIONS[name]
                valid = value in ("true", "false") if kind == "check" else bool(re.fullmatch(r"[0-9]+", value))
                if valid:
                    report["skipped"][name] = value
                else:
                    report["errors"].append(f"invalid unsupported suite option: {name}")
            else:
                report["errors"].append(f"unsupported option: {name}")
            continue
        kind, declaration = declarations[name]
        error = option_validation_error(kind, declaration, value)
        if error:
            report["errors"].append(f"{name}: {error}")
    if report["errors"]:
        report["ready"] = False
        return report
    for name, value in options.items():
        if name in report["skipped"]:
            continue
        command = (
            f"setoption name {name}" if declarations[name][0] == "button" else f"setoption name {name} value {value}"
        )
        send(proc, command, lines)
        report["applied"][name] = value
    send(proc, "isready", lines)
    report["ready"] = read_until(out, lambda line: line == "readyok", ready_timeout_sec(options), lines) is not None
    report["errors"].extend(error for error in engine_errors(lines) if error not in report["errors"])
    return report


def ready_timeout_sec(options: dict[str, str]) -> float:
    try:
        hash_mb = int(options.get("USI_Hash", "0"))
    except (TypeError, ValueError):
        hash_mb = 0
    return min(300.0, max(READYOK_MIN_TIMEOUT_SEC, READYOK_MIN_TIMEOUT_SEC + hash_mb / 1024.0))


def run_case_in_process(
    proc: subprocess.Popen[str],
    out: queue.Queue[str | None],
    case: dict[str, Any],
    index: int,
    opts: dict[str, str],
    timeout_sec: float,
    mate_time_ms: int,
    allow_timeout: bool,
    send_usinewgame: bool,
    start: float,
    usi_ready: bool,
    log_dir: Path | None = None,
    initial_lines: list[str] | None = None,
    configure_options: bool = True,
    option_report: dict[str, Any] | None = None,
    settings_dir: Path | None = None,
) -> dict[str, Any]:
    lines = list(initial_lines or [])
    report = option_report
    if configure_options:
        report = (
            configure_engine(proc, out, case["engine_opts"], opts, lines, settings_dir)
            if usi_ready
            else {
                "requested": effective_options(case, opts),
                "applied": {},
                "skipped": {},
                "errors": [],
                "ready": False,
            }
        )
    assert report is not None
    attempted = usi_ready and report["ready"] and not report["errors"]
    result = None
    if attempted:
        if send_usinewgame:
            send(proc, "usinewgame", lines)
        send(proc, f"position sfen {case['sfen']}", lines)
        send(proc, f"go {case.get('go', 'mate')} {mate_time_ms}", lines)
        result = read_until(
            out,
            lambda line: line.startswith("checkmate") or line.startswith("bestmove"),
            timeout_sec,
            lines,
        )
        if result is not None:
            drain_available_output(out, lines)

    engine_returncode = proc.poll()
    go = case.get("go", "mate")
    byoyomi_moves: list[str] | None = None
    byoyomi_reasons: list[str] = []
    judged_result = result
    if go == "byoyomi":
        # bestmove と multipv 1 の手順を `checkmate <手順>` に直し、go mate と同じ期待値で判定する。
        byoyomi_moves, byoyomi_len = byoyomi_pv(lines)
        judged_result = "checkmate " + " ".join(byoyomi_moves) if byoyomi_len is not None else None
        bestmove = result.split()[1] if result is not None and result.startswith("bestmove ") else None
        if result is not None and byoyomi_moves and bestmove != byoyomi_moves[0]:
            byoyomi_reasons.append("bestmove_mismatch")
    mate_len = parse_mate_len(judged_result)
    # PvMode=Off は証明済みの初手だけを `checkmate <初手>` で返す。手数は主張できないので mate_len は None にする。
    root_only_proof = result is not None and any(
        re.fullmatch(
            r"kh_mate_proof status=proven pv=root_only root=(?:[1-9][a-i][1-9][a-i]\+?|[PLNSGBR]\*[1-9][a-i])",
            extract_info_string(line) or "",
        )
        and result == "checkmate " + (extract_info_string(line) or "").rsplit("=", 1)[1]
        for line in lines
    )
    if root_only_proof:
        mate_len = None
    pv_quality = info_string_messages(lines, "kh_pv_quality")
    status, reasons = (
        judge(
            judged_result,
            mate_len,
            case["expected"],
            allow_timeout,
            pv_exit_reason(pv_quality),
            pv_quality_field(pv_quality, "origin"),
        )
        if attempted
        else ("fail", [])
    )
    if attempted and byoyomi_reasons:
        status = "fail"
        reasons.extend(byoyomi_reasons)
    all_errors = list(dict.fromkeys([*report["errors"], *engine_errors(lines)]))
    if all_errors:
        status = "fail"
        reasons.append("option_error" if report["errors"] else "engine_error")
    if not usi_ready or (not report["ready"] and not report["errors"]):
        status = "fail"
        reasons.append("handshake_failed")
    if attempted and result is None:
        status = "fail"
        reasons.append("result_timeout")
        if engine_returncode is not None:
            reasons.append("engine_exited")
            lines.append(f"! engine exited before final result: returncode={engine_returncode}")

    log_path = write_case_log(log_dir, index, case, lines)
    proof_lines = [
        line
        for line in lines
        if re.fullmatch(
            r"kh_mate_proof status=proven pv=checking root=(?:[1-9][a-i][1-9][a-i]\+?|[PLNSGBR]\*[1-9][a-i])",
            extract_info_string(line) or "",
        )
    ]
    return {
        "schema": "run_usi_cases.v1",
        "version": OUTPUT_SCHEMA_VERSION,
        "index": index,
        "suite": case["suite"],
        "name": case["name"],
        "status": status,
        "reasons": reasons,
        "requested_options": report["requested"],
        "sent_options": report["applied"],
        "skipped_options": report["skipped"],
        "option_errors": all_errors,
        "elapsed_ms": int((time.monotonic() - start) * 1000),
        "nodes": last_info_value(lines, "nodes"),
        "hashfull": last_info_value(lines, "hashfull"),
        "tt_gc_pressure_count": info_string_count(lines, "tt gc pressure"),
        "root_shorter_query_start_count": info_string_count(lines, "root shorter proof query start"),
        "root_shorter_query_starts": info_string_messages(
            lines,
            "root shorter proof query start",
        ),
        "pv_rejection_count": len(pv_rejection_messages(lines, limit=len(lines))),
        "pv_rejections": pv_rejection_messages(lines),
        "pv_acceptance_count": len(pv_acceptance_messages(lines, limit=len(lines))),
        "pv_acceptances": pv_acceptance_messages(lines),
        "pre_pv_proofs": info_string_messages(lines, "pre pv proof:"),
        "pv_construction_start_count": info_string_count(lines, "pv construction start"),
        "pv_construction_starts": info_string_messages(
            lines,
            "pv construction start",
        ),
        "pv_construction_result_count": info_string_count(lines, "pv construction result"),
        "pv_construction_results": info_string_messages(
            lines,
            "pv construction result",
        ),
        "pv_validation_failure_count": info_string_count(lines, "pv validation failed"),
        "pv_validation_failures": info_string_messages(
            lines,
            "pv validation failed",
        ),
        "resolve_mate_stall_count": info_string_count(lines, "resolve-mate stall"),
        "resolve_mate_stalls": info_string_messages(
            lines,
            "resolve-mate stall",
        ),
        "resolve_mate_query_count": info_string_count(lines, "resolve-mate query"),
        "resolve_mate_queries": info_string_messages(
            lines,
            "resolve-mate query",
        ),
        "resolve_mate_progress_count": info_string_count(lines, "resolve-mate progress"),
        "resolve_mate_progresses": info_string_messages(
            lines,
            "resolve-mate progress",
        ),
        "resolve_mate_fail_count": info_string_count(lines, "resolve-mate fail"),
        "resolve_mate_fails": info_string_messages(
            lines,
            "resolve-mate fail",
        ),
        "tt_gc_used_after_permille": last_info_string_key_value(
            lines,
            "tt gc pressure",
            "used_after_permille",
        ),
        "tt_gc_pressure_streak": last_info_string_key_value(
            lines,
            "tt gc pressure",
            "pressure_streak",
        ),
        "result": result,
        "go": go,
        "pv": None if byoyomi_moves is None else " ".join(byoyomi_moves),
        "engine_returncode": engine_returncode,
        "mate_len": mate_len,
        "proof_without_pv": root_only_proof,
        "proof_nodes": last_info_value(proof_lines, "nodes"),
        "proof_elapsed_ms": last_info_value(proof_lines, "time"),
        "pv_quality": pv_quality,
        "log_path": log_path,
        "sfen": case["sfen"],
    }


class ReusedUsiProcess:
    def __init__(self, engine: Path, suite_options: dict[str, Any], overrides: dict[str, str]) -> None:
        self.proc = subprocess.Popen(
            [str(engine)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
        )
        self.out: queue.Queue[str | None] = queue.Queue()
        self.reader = threading.Thread(target=enqueue_output, args=(self.proc, self.out), daemon=True)
        self.reader.start()
        self.init_lines: list[str] = []
        usiok = initialize_usi(self.proc, self.out, self.init_lines)
        self.option_report = (
            configure_engine(self.proc, self.out, suite_options, overrides, self.init_lines)
            if usiok is not None
            else {
                "requested": {**suite_options, **overrides},
                "applied": {},
                "skipped": {},
                "errors": [],
                "ready": False,
            }
        )
        self.usi_ready = usiok is not None

    def run(
        self,
        case: dict[str, Any],
        index: int,
        opts: dict[str, str],
        timeout_sec: float,
        mate_time_ms: int,
        allow_timeout: bool,
        log_dir: Path | None,
    ) -> dict[str, Any]:
        start = time.monotonic()
        return run_case_in_process(
            self.proc,
            self.out,
            case,
            index,
            opts,
            timeout_sec,
            mate_time_ms,
            allow_timeout,
            False,
            start,
            self.usi_ready,
            log_dir,
            self.init_lines,
            False,
            self.option_report,
        )

    def close(self) -> None:
        if self.proc.poll() is None:
            send(self.proc, "quit", [])
            try:
                self.proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.reader.join(timeout=5.0)
        if self.proc.stdin is not None and not self.proc.stdin.closed:
            self.proc.stdin.close()
        if self.proc.stdout is not None and not self.proc.stdout.closed and not self.reader.is_alive():
            self.proc.stdout.close()


def effective_options(case: dict[str, Any], opts: dict[str, str]) -> dict[str, str]:
    return {**case["engine_opts"], **opts}


def case_listing_row(
    case: dict[str, Any],
    index: int,
    opts: dict[str, str],
    mate_time_ms: int,
) -> dict[str, Any]:
    return {
        "schema": "run_usi_cases.list_cases.v1",
        "version": OUTPUT_SCHEMA_VERSION,
        "index": index,
        "suite": case["suite"],
        "name": case["name"],
        "expected": case["expected"],
        "engine_opts": case["engine_opts"],
        "effective_options": effective_options(case, opts),
        "time_limit": case["time_limit"],
        "go": case.get("go", "mate"),
        "mate_time_ms": mate_time_ms,
        "sfen": case["sfen"],
    }


def main() -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Run YAML or plain .sfen shogi cases against a USI engine. "
            "Each case result is printed as one JSON object on stdout; "
            "the summary is printed on stderr."
        ),
        formatter_class=HelpFormatter,
        epilog="""examples:
  python3 source/engine/user-engine/script/run_usi_cases.py source/engine/user-engine/tests/integration/short1000_exact_length.yaml --timeout-sec 5 --threads 4
  python3 source/engine/user-engine/script/run_usi_cases.py source/engine/user-engine/tests/integration/pv_single_thread_regressions.yaml --list-cases
  python3 source/engine/user-engine/script/run_usi_cases.py source/engine/user-engine/tests/integration/pv_single_thread_regressions.yaml --indices 1-4 --hash 1024 --timeout-sec 30 --threads 4
  python3 source/engine/user-engine/script/run_usi_cases.py /path/to/cases.sfen --max-cases 10 --nodes-limit 100000 --allow-timeout --threads 4
  python3 source/engine/user-engine/script/run_usi_cases.py --print-schema
""",
    )
    parser.add_argument(
        "case_file",
        type=Path,
        nargs="?",
        help="YAML suite or plain .sfen file. Required unless --print-schema is used.",
    )
    parser.add_argument(
        "-e",
        "--engine",
        type=Path,
        default=Path("source/kh-usi-engine"),
        help="USI engine executable.",
    )
    parser.add_argument(
        "--indices",
        type=parse_indices,
        help="Comma-separated zero-based indices or inclusive ranges, e.g. 0,2-4.",
    )
    parser.add_argument("--max-cases", type=int, help="Run at most this many cases.")
    parser.add_argument(
        "--timeout-sec",
        type=float,
        default=30.0,
        help="Wall-clock timeout for one case.",
    )
    parser.add_argument(
        "--mate-time-ms",
        type=int,
        help="USI go mate (or go byoyomi) time in milliseconds. Defaults to the case time_limit or 7200000.",
    )
    parser.add_argument("--threads", type=int, help="USI Threads (required; no implicit engine default).")
    parser.add_argument(
        "--jobs",
        type=int,
        default=1,
        help="Number of cases to run in parallel, one USI process each. Output keeps the case order.",
    )
    parser.add_argument("--hash", type=int, help="Override USI_Hash in MB.")
    parser.add_argument("--nodes-limit", type=int, help="Override USI NodesLimit.")
    parser.add_argument("--pv-interval", type=int, help="Override USI PvInterval.")
    parser.add_argument(
        "--allow-timeout",
        action="store_true",
        help="Accept 'checkmate timeout' as status timeout when the expected checks pass; counted in the summary",
    )
    parser.add_argument(
        "--reuse-process",
        action="store_true",
        help="Reuse one USI process. Requires all selected cases to use the same options.",
    )
    parser.add_argument(
        "--send-usinewgame",
        action="store_true",
        help="Send USI usinewgame before position/go. Useful for engines that require it.",
    )
    parser.add_argument(
        "--list-cases",
        action="store_true",
        help="Print selected case metadata as JSONL and exit without starting the engine.",
    )
    parser.add_argument(
        "--option",
        action="append",
        default=[],
        help="USI option override as NAME=VALUE",
    )
    parser.add_argument(
        "--setting",
        action="append",
        default=[],
        help="SearchParameterFile key as KEY=JSON_VALUE, merged over each case's settings (e.g. root_retsq_line=false)",
    )
    parser.add_argument(
        "--construction-margin",
        type=int,
        help="Relax expectations for the normal PV construction: allow mate_len/max_mate_len + N plies, "
        "ignore exit/pv_prefix/forbidden_pv_moves, and fail on origin=fallback",
    )
    parser.add_argument(
        "--log-dir",
        type=Path,
        help="Write a full USI transcript for each case under this directory.",
    )
    parser.add_argument(
        "--print-schema",
        action="store_true",
        help="Print the JSONL output schema and exit without running the engine.",
    )
    args = parser.parse_args()

    if args.print_schema:
        print(json.dumps(output_schema(), ensure_ascii=False, indent=2))
        return 0

    if args.case_file is None:
        parser.error("case_file is required unless --print-schema is used")
    if args.threads is None and not args.list_cases:
        parser.error("--threads is required (no implicit engine default; pass e.g. --threads 4)")
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.reuse_process and args.jobs > 1:
        parser.error("--jobs is not supported with --reuse-process")
    if args.reuse_process and args.send_usinewgame:
        parser.error("--send-usinewgame is not supported with --reuse-process")

    try:
        _, cases = load_cases(args.case_file)
    except ValueError as exc:
        parser.error(str(exc))
    try:
        opts = option_overrides(args)
        RUNNER_SETTINGS.update(parse_settings(args.setting))
    except ValueError as exc:
        parser.error(str(exc))
    if args.construction_margin is not None:
        if args.construction_margin < 0:
            parser.error("--construction-margin must be non-negative")
        for case in cases:
            if case["expected"].get("result", "proven") == "proven":
                case["expected"] = relax_for_construction(case["expected"], args.construction_margin)
    selected = [(i, case) for i, case in enumerate(cases) if args.indices is None or i in args.indices]
    if args.max_cases is not None:
        selected = selected[: args.max_cases]

    if not selected:
        parser.error("no cases selected (empty case file, or --indices/--max-cases matched nothing)")

    if args.list_cases:
        for index, case in selected:
            mate_time_ms = args.mate_time_ms or case["time_limit"] or 7200000
            print(
                json.dumps(
                    case_listing_row(case, index, opts, mate_time_ms),
                    ensure_ascii=False,
                ),
                flush=True,
            )
        return 0

    reuse_options: dict[str, str] = {}
    if args.reuse_process and selected:
        reuse_options = effective_options(selected[0][1], opts)
        for _, case in selected[1:]:
            if effective_options(case, opts) != reuse_options:
                raise ValueError("--reuse-process requires identical effective engine options")

    failures = 0
    timeouts = 0
    session: ReusedUsiProcess | None = None

    def run_selected(item: tuple[int, dict[str, Any]]) -> dict[str, Any]:
        nonlocal session
        index, case = item
        mate_time_ms = args.mate_time_ms or case["time_limit"] or 7200000
        if session is None:
            return run_case(
                args.engine,
                case,
                index,
                opts,
                args.timeout_sec,
                mate_time_ms,
                args.allow_timeout,
                args.send_usinewgame,
                args.log_dir,
            )
        result = session.run(case, index, opts, args.timeout_sec, mate_time_ms, args.allow_timeout, args.log_dir)
        if "result_timeout" in result["reasons"]:
            session.close()
            session = ReusedUsiProcess(args.engine, selected[0][1]["engine_opts"], opts)
        return result

    executor = concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) if args.jobs > 1 else None
    try:
        if args.reuse_process:
            session = ReusedUsiProcess(args.engine, selected[0][1]["engine_opts"], opts)

        for result in (executor.map if executor else map)(run_selected, selected):
            failures += result["status"] == "fail"
            timeouts += result["status"] == "timeout"
            print(json.dumps(result, ensure_ascii=False), flush=True)
    finally:
        if executor is not None:
            executor.shutdown(cancel_futures=True)
        if session is not None:
            session.close()

    print(
        json.dumps(
            {
                "schema": "run_usi_cases_summary",
                "version": OUTPUT_SCHEMA_VERSION,
                "summary": {"total": len(selected), "failures": failures, "timeouts": timeouts},
            },
            ensure_ascii=False,
        ),
        file=sys.stderr,
    )
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
