import { createServer } from "node:http";
import { readFile } from "node:fs/promises";
import { extname, resolve, sep } from "node:path";
import { createRequire } from "node:module";
const { chromium } = createRequire(import.meta.url)("playwright");
const base = resolve("source/engine/user-engine/wasm");
const output = resolve(process.env.KH_WASM_OUT || `${base}/out`);
const workerPath = process.env.KH_WASM_MULTI === "1" ? "/multi-browser-worker.mjs" : "/browser-worker.mjs";
const mime = { ".js": "text/javascript", ".mjs": "text/javascript", ".wasm": "application/wasm" };
const server = createServer(async (req, res) => {
  const url = new URL(req.url, "http://localhost");
  if (url.pathname !== "/without-isolation") {
    res.setHeader("Cross-Origin-Opener-Policy", "same-origin");
    res.setHeader("Cross-Origin-Embedder-Policy", "require-corp");
  }
  if (url.pathname === "/" || url.pathname === "/without-isolation") {
    res.setHeader("Content-Type", "text/html");
    res.end("<!doctype html><title>KH wasm test</title>");
    return;
  }
  const assetRoot = url.pathname.startsWith("/out/") ? output : base;
  const assetPath = url.pathname.startsWith("/out/") ? url.pathname.slice(4) : url.pathname;
  const path = resolve(assetRoot, `.${assetPath}`);
  if (!path.startsWith(assetRoot + sep)) { res.writeHead(403).end(); return; }
  try {
    res.setHeader("Content-Type", mime[extname(path)] || "application/octet-stream");
    res.end(await readFile(path));
  } catch {
    res.writeHead(404).end();
  }
});
await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
const origin = `http://127.0.0.1:${server.address().port}`;
let browser;
try {
  browser = await chromium.launch({ headless: true, args: ["--no-sandbox", "--disable-dev-shm-usage"] });
  const page = await browser.newPage();
  page.on("pageerror", (error) => console.error("page error:", error));
  await page.goto(`${origin}/without-isolation`);
  if (await page.evaluate(() => crossOriginIsolated)) throw new Error("unisolated page unexpectedly isolated");
  console.log("unisolated context detected; pthread module was not started");
  await page.goto(origin);
  if (!(await page.evaluate(() => crossOriginIsolated))) throw new Error("isolated page missing isolation");
  await page.exposeFunction("reportKhTrace", (line) => console.log(line));
  const result = await page.evaluate((workerPath) => new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error("browser smoke timeout")), 90000);
    const worker = new Worker(workerPath, { type: "module" });
    worker.onerror = (event) => { clearTimeout(timer); reject(new Error(event.message)); };
    worker.onmessage = ({ data }) => {
      if (data.type === "trace" || data.type === "stderr") window.reportKhTrace(data.line);
      if (data.type === "result") { clearTimeout(timer); worker.terminate(); resolve(data.result); }
      if (data.type === "error") { clearTimeout(timer); worker.terminate(); reject(new Error(data.message)); }
    };
  }), workerPath);
  if (result !== "PASS") throw new Error(`unexpected result: ${result}`);
  console.log("BROWSER PASS");
} finally {
  try {
    if (browser) await browser.close();
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}
