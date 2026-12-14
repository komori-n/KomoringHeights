import createEngine from "./out/kh.js";
import { runSmoke } from "./smoke.mjs";

const moduleURL = new URL("./out/kh.js", import.meta.url).href;
try {
  if (!self.crossOriginIsolated) throw new Error("cross-origin isolation is required for this pthread build");
  const engine = await createEngine({
    locateFile: (name) => new URL(name, moduleURL).href,
    mainScriptUrlOrBlob: moduleURL,
    printErr: (line) => self.postMessage({ type: "stderr", line }),
  });
  const result = await runSmoke(engine, (line) => {
    if (line.startsWith("> ") || line.startsWith("CLOCK ") ||
        /^< (usiok|readyok|bestmove|checkmate|info string invalid)/.test(line))
      self.postMessage({ type: "trace", line });
  });
  self.postMessage({ type: "result", result });
} catch (error) {
  self.postMessage({ type: "error", message: String(error?.stack || error) });
}
