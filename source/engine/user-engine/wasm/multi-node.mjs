import { pathToFileURL } from "node:url";
import { resolve } from "node:path";
import { runMultiInstance } from "./multi-instance.mjs";

const path = resolve(process.argv[2] || "source/engine/user-engine/wasm/out/kh.js");
const url = pathToFileURL(path).href;
const createEngine = (await import(url)).default;
const create = () => createEngine({ locateFile: (name) => new URL(name, url).pathname, mainScriptUrlOrBlob: path });
const timeout = setTimeout(() => { console.error("multi-instance test timed out"); process.exit(1); }, 90000);
try {
  console.log(await runMultiInstance(create, (line) => console.log(line)));
} finally {
  clearTimeout(timeout);
}
