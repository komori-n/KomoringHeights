import { pathToFileURL } from "node:url";
import { dirname, join, resolve } from "node:path";
import { runSmoke } from "./smoke.mjs";

const path = resolve(process.argv[2] || "source/engine/user-engine/wasm/out/kh.js");
const url = pathToFileURL(path).href;
const createEngine = (await import(url)).default;
// ShogiHome v1.30.0 desktop (src/background/usi/wasm/runner.ts) passes exactly these Module properties.
// The Emscripten link setting INCOMING_MODULE_JS_API must accept all of them.
const engine = await createEngine({
  printErr: (line) => console.error(`stderr: ${line}`),
  locateFile: (name) => join(dirname(path), name),
  mainScriptUrlOrBlob: path,
  thisProgram: "./this.program",
  arguments: [],
});
try {
  console.log(await runSmoke(engine, (line) => console.log(line)));
} catch (error) {
  console.error(error);
  engine.terminate();
  process.exitCode = 1;
}
