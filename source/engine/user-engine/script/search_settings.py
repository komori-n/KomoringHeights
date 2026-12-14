"""診断・実験用の設定を `SearchParameterFile` の JSON として渡す共有ヘルパー。

診断・実験用の USI オプションと環境変数 `KH_PV_*` は、`SearchParameterFile` の JSON（キー名 `diag_*` など）へ移した。
また、`FinalPvConstruction`・`PvValidation`・`PvConstructionMode` は `PvMode` に統合し、
`PvCertifiedRepair` は JSON キー `pv_certified_repair` へ移した。
エンジン本体は旧 USI オプションを受け付けないため、スクリプト側の旧名変換はこのモジュールだけが持つ。
"""

from __future__ import annotations

import atexit
import hashlib
import json
import tempfile
from pathlib import Path
from typing import Any, Mapping

# 旧 USI オプション名 -> JSON キー。値は true/false。None は対応するキーが無い（廃止）。
LEGACY_USI_BOOL_OPTIONS: dict[str, str | None] = {
    "DebugOutput": "diag_debug_output",
    "FinalEntryStats": None,
    "TtMoveStats": None,
    "PvCorridor": None,
    "PvLengthFirst": "pv_length_first",
    "PvDiagnostics": None,
}
# 旧環境変数名 -> (JSON キー, 型)。型は bool（値 "1" のとき true）、text（文字列）、int（符号なし整数）。
LEGACY_ENV: dict[str, tuple[str, str]] = {
    "KH_PV_TRACE": ("diag_pv_trace", "bool"),
    "KH_PV_WORK_LIMITS": ("diag_pv_work_limits", "text"),
    "KH_PV_CAPTURE": ("diag_pv_capture", "text"),
    "KH_PV_CAPTURE_VERSION": ("diag_pv_capture_version", "int"),
}
# 旧 `PvCertifiedRepair` の値 -> `pv_certified_repair`。倍率の `x1`/`x2`/`x4` は廃止したので ON とみなす。
LEGACY_REPAIR_VALUES = {"Off": False, "On": True, "x1": True, "x2": True, "x4": True}
# 旧 USI オプション名のうち `PvMode` へ統合したもの。
LEGACY_PV_MODE_OPTIONS = ("FinalPvConstruction", "PvValidation", "PvConstructionMode")
DEBUG_OUTPUT_KEY = "diag_debug_output"
DISABLE_FAIL_SAFE_KEY = "diag_pv_disable_fail_safe"
# 実行スクリプトが既定で足すキー。詳細な info string を出し、構築失敗を検出できるよう手順構築の fallback は止める。
RUNNER_DEFAULTS: dict[str, Any] = {DEBUG_OUTPUT_KEY: True, DISABLE_FAIL_SAFE_KEY: True}
SEARCH_PARAMETER_FILE = "SearchParameterFile"
DEPRECATION_MARKER = "is deprecated"

_temp_dir: tempfile.TemporaryDirectory[str] | None = None


def _scratch_dir() -> Path:
    """設定ファイルを置く、プロセス終了時に消える一時ディレクトリ。"""
    global _temp_dir
    if _temp_dir is None:
        _temp_dir = tempfile.TemporaryDirectory(prefix="kh-search-settings-")
        atexit.register(_temp_dir.cleanup)
    return Path(_temp_dir.name)


def parse_bool(value: Any) -> bool:
    text = str(value).strip().lower()
    if text in ("1", "true", "yes", "on"):
        return True
    if text in ("0", "false", "no", "off"):
        return False
    raise ValueError(f"invalid boolean value: {value!r}")


def split_env(env: Mapping[str, str]) -> tuple[dict[str, str], dict[str, Any]]:
    """環境変数から、移行済みの `KH_PV_*` を取り除き、同じ意味の JSON キーへ変換する。

    戻り値は (取り除いた後の環境変数, JSON キーの設定)。bool の変数は値 "1" のときだけ true にする。
    """
    rest: dict[str, str] = {}
    settings: dict[str, Any] = {}
    for name, value in env.items():
        entry = LEGACY_ENV.get(name)
        if entry is None:
            rest[name] = value
            continue
        key, kind = entry
        if kind == "bool":
            settings[key] = value == "1"
        elif kind == "int":
            settings[key] = int(value)
        else:
            settings[key] = value
    return rest, settings


def legacy_pv_mode(options: Mapping[str, Any]) -> str | None:
    """旧 `FinalPvConstruction`・`PvValidation`・`PvConstructionMode` から `PvMode` の値を求める。旧名が無ければ None。

    旧仕様の優先順位に合わせる。`FinalPvConstruction=false` なら Off、`PvValidation=false` なら Fast
    （このとき `PvConstructionMode` は無効だった）、それ以外は Quality。
    `PvConstructionMode=ValidityFirst` に対応する値はもう無いので ValueError にする。
    """
    if not any(name in options for name in LEGACY_PV_MODE_OPTIONS):
        return None
    if not parse_bool(options.get("FinalPvConstruction", True)):
        return "Off"
    if not parse_bool(options.get("PvValidation", True)):
        return "Fast"
    construction = str(options.get("PvConstructionMode", "QualityFirst"))
    if construction != "QualityFirst":
        raise ValueError(f"invalid PvConstructionMode value: {construction!r}")
    return "Quality"


def split_options(options: Mapping[str, Any]) -> tuple[dict[str, Any], dict[str, Any]]:
    """USI オプションから旧名を取り除き、新しい USI オプションと JSON キーへ変換する。

    - 診断系の旧名は JSON キーへ変換する。
    - `FinalPvConstruction`・`PvValidation`・`PvConstructionMode` は `PvMode` へ統合する。
      新旧が同時に指定されたら ValueError にする。
    - `PvCertifiedRepair` は `pv_certified_repair` キーへ変換する。

    戻り値は (新しい USI オプション, JSON キーの設定)。
    """
    rest: dict[str, Any] = {}
    settings: dict[str, Any] = {}
    for name, value in options.items():
        if name in LEGACY_USI_BOOL_OPTIONS:
            key = LEGACY_USI_BOOL_OPTIONS[name]
            if key is not None:
                settings[key] = parse_bool(value)
        elif name in LEGACY_PV_MODE_OPTIONS:
            continue
        elif name == "PvCertifiedRepair":
            if str(value) not in LEGACY_REPAIR_VALUES:
                raise ValueError(f"invalid PvCertifiedRepair value: {value!r}")
            settings["pv_certified_repair"] = LEGACY_REPAIR_VALUES[str(value)]
        else:
            rest[name] = value
    converted_mode = legacy_pv_mode(options)
    if converted_mode is not None:
        if "PvMode" in rest:
            raise ValueError("both PvMode and its legacy options are specified")
        rest["PvMode"] = converted_mode
    return rest, settings


def write_settings_file(
    settings: Mapping[str, Any], base_path: str | Path | None = None, directory: Path | None = None
) -> Path:
    """設定キーを JSON ファイルへ書き出してパスを返す。

    `base_path` に既存の評価パラメータ JSON があれば、その内容へ設定キーを足す（同名キーは設定を優先する）。
    同じ内容は同じファイル名になるため、複数回呼んでも衝突しない。
    """
    merged: dict[str, Any] = {}
    if base_path:
        loaded = json.loads(Path(base_path).read_text(encoding="utf-8"))
        if not isinstance(loaded, dict):
            raise ValueError(f"search parameter file must contain a JSON object: {base_path}")
        merged.update(loaded)
    merged.update(settings)
    text = json.dumps(merged, ensure_ascii=False, indent=2, sort_keys=True) + "\n"
    digest = hashlib.sha256(text.encode("utf-8")).hexdigest()[:16]
    target_dir = directory if directory is not None else _scratch_dir()
    target_dir.mkdir(parents=True, exist_ok=True)
    path = target_dir / f"search_settings_{digest}.json"
    path.write_text(text, encoding="utf-8")
    return path


def apply_to_options(
    options: Mapping[str, Any],
    settings: Mapping[str, Any] | None = None,
    directory: Path | None = None,
    defaults: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    """`options`（USI オプション）に JSON キーを `SearchParameterFile` として加えた辞書を返す。

    `options` に旧名が残っていれば、ここで新しい USI オプションと JSON キーへ変換する。JSON キーの優先順位は
    `settings`、`options` の旧名、`defaults` の順。設定キーが何も無ければ、変換した USI オプションだけを返す。
    """
    rest, converted = split_options(options)
    merged = {**(defaults or {}), **converted, **(settings or {})}
    if not merged:
        return rest
    rest[SEARCH_PARAMETER_FILE] = str(write_settings_file(merged, rest.get(SEARCH_PARAMETER_FILE) or None, directory))
    return rest


def is_deprecation_warning(line: str) -> bool:
    """エンジンが出した、旧名（USI オプション・環境変数）の使用を知らせる警告行か。"""
    return "info string warning:" in line and DEPRECATION_MARKER in line
