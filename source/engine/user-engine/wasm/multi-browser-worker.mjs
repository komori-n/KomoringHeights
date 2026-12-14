import createEngine from "./out/kh.js";
import { runMultiInstance } from "./multi-instance.mjs";

const moduleURL = new URL("./out/kh.js", import.meta.url).href;
try {
  if (!self.crossOriginIsolated) throw new Error("cross-origin isolation is required for this pthread build");
  const create = () => createEngine({
    locateFile: (name) => new URL(name, moduleURL).href,
    mainScriptUrlOrBlob: moduleURL,
    printErr: (line) => self.postMessage({ type: "stderr", line }),
  });
  const result = await runMultiInstance(create, (line) => self.postMessage({ type: "trace", line }));
  self.postMessage({ type: "result", result });
} catch (error) {
  self.postMessage({ type: "error", message: String(error?.stack || error) });
}
