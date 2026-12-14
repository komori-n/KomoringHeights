"""ShogiHomeがWasmエンジンのModuleへ渡すプロパティを、リンク設定が受け付けることを確認する。

Emscriptenは INCOMING_MODULE_JS_API に無いプロパティを渡されると起動時にabortする。
ここでEmscriptenを必要とするビルドは行わず、Makefileの設定だけを検査する。
実成果物での起動確認は、KH_WASM_OUTにkh.jsのあるディレクトリを指定すると行う。
"""

import json
import os
import re
import subprocess
import unittest
from pathlib import Path

WASM_DIR = Path(__file__).resolve().parents[2] / "wasm"

# ShogiHome v1.30.0 のデスクトップ版 (src/background/usi/wasm/runner.ts) と
# Web版 (src/renderer/wasm-engine/engine.worker.ts) がファクトリーへ渡すプロパティの和集合。
SHOGIHOME_MODULE_PROPERTIES = {
    "printErr",
    "locateFile",
    "mainScriptUrlOrBlob",
    "thisProgram",
    "arguments",
}


def incoming_module_js_api():
    text = (WASM_DIR / "Makefile").read_text(encoding="utf-8")
    match = re.search(r"-sINCOMING_MODULE_JS_API='\[([^\]]*)\]'", text)
    if match is None:
        raise AssertionError("INCOMING_MODULE_JS_API not found in wasm/Makefile")
    return set(re.findall(r'"([^"]+)"', match.group(1)))


def adapter_constant(name):
    text = (WASM_DIR / "adapter.cpp").read_text(encoding="utf-8")
    match = re.search(rf"constexpr std::uint64_t {name} = (\d+);", text)
    if match is None:
        raise AssertionError(f"{name} not found in wasm/adapter.cpp")
    return int(match.group(1))


def link_setting(name):
    text = (WASM_DIR / "Makefile").read_text(encoding="utf-8")
    match = re.search(rf"-s{name}=(\d+)", text)
    if match is None:
        raise AssertionError(f"{name} not found in wasm/Makefile")
    return int(match.group(1))


class WasmModuleOptionsTest(unittest.TestCase):
    def test_accepts_every_shogihome_module_property(self):
        missing = SHOGIHOME_MODULE_PROPERTIES - incoming_module_js_api()
        self.assertEqual(set(), missing)

    def test_engine_json_matches_adapter_ranges(self):
        options = {o["name"]: o for o in json.loads((WASM_DIR / "engine.json").read_text(encoding="utf-8"))["options"]}
        self.assertEqual(
            (adapter_constant("kHashDefaultMb"), adapter_constant("kHashMinMb"), adapter_constant("kHashMaxMb")),
            (options["USI_Hash"]["default"], options["USI_Hash"]["min"], options["USI_Hash"]["max"]),
        )
        self.assertEqual(adapter_constant("kThreadsMax"), options["Threads"]["max"])

    def test_link_settings_cover_option_maximums(self):
        """最大のUSI_Hashと最大Threadsでも、Wasmメモリとpthread poolが足りる設定であることを確認する。"""
        mib = 1024 * 1024
        maximum_memory = link_setting("MAXIMUM_MEMORY")
        # wasm32のアドレス空間は4 GiBまで。置換表は連続確保なので、探索スタック等のために1 GiB以上の余裕を残す。
        self.assertLessEqual(maximum_memory, 4096 * mib)
        self.assertGreaterEqual(maximum_memory - adapter_constant("kHashMaxMb") * mib, 1024 * mib)
        # 制御pthreadとタイマーpthreadに探索threadを足した本数がpoolに収まる。
        self.assertGreaterEqual(link_setting("PTHREAD_POOL_SIZE"), adapter_constant("kThreadsMax") + 2)

    @unittest.skipUnless(os.environ.get("KH_WASM_OUT"), "KH_WASM_OUT is not set")
    def test_node_smoke_with_shogihome_options(self):
        kh_js = Path(os.environ["KH_WASM_OUT"]) / "kh.js"
        result = subprocess.run(
            ["node", str(WASM_DIR / "node-smoke.mjs"), str(kh_js)],
            capture_output=True,
            text=True,
            timeout=300,
        )
        self.assertEqual(0, result.returncode, result.stderr[-2000:])


if __name__ == "__main__":
    unittest.main()
