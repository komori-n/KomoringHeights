// Behavioral checks shared by the Node and browser harnesses.
const sfen = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1";
const noMate = "4k4/9/9/9/9/9/9/9/4K4 b - 1";
const mateLine = "R*8e 9e8e R*8f 8e9e 4b5a";

export async function runSmoke(engine, report) {
  const lines = [];
  let wake = () => {};
  const receive = (line) => { lines.push(line); wake(); };
  engine.addMessageListener(receive);
  const send = (line) => { report(`> ${line}`); engine.postMessage(line); };
  const wait = async (test, timeout = 20000) => {
    const deadline = Date.now() + timeout;
    while (Date.now() < deadline) {
      while (lines.length) {
        const line = lines.shift();
        report(`< ${line}`);
        if (line.startsWith("Error!")) throw new Error(line);
        if (test(line)) return line;
      }
      await new Promise((resolve) => {
        const timer = setTimeout(resolve, Math.min(50, Math.max(1, deadline - Date.now())));
        wake = () => { clearTimeout(timer); resolve(); };
      });
    }
    throw new Error("timed out waiting for engine output");
  };
  const assert = (condition, message) => { if (!condition) throw new Error(message); };
  const terminal = (line) => line === "checkmate" || line.startsWith("checkmate ");

  send("usi");
  const seenOptions = [];
  await wait((line) => { if (line.startsWith("option ")) seenOptions.push(line); return line === "usiok"; });
  assert(seenOptions.some((line) => line.includes("name USI_Hash type spin default 256 min 16 max 2000")), "hash option");
  send("  setoption name USI_Ponder value false");
  send("setoption name PvInterval value 1");
  send("isready");
  await wait((line) => line === "readyok");
  send(`position sfen ${noMate}`);
  send("go mate 10000");
  assert(await wait(terminal) === "checkmate nomate", "no-mate result");

  send(`  position sfen ${sfen}`);
  send("  go mate 10000 nodes 0");
  const result = await wait(terminal, 30000);
  assert(result === `checkmate ${mateLine}`, `mate result ${result}`);

  send("position sfen 8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1 moves G*2b");
  send("go mate 10000");
  const zero = await wait(terminal, 30000);
  assert(zero === "checkmate", `zero-ply result ${zero}`);

  send("position sfen 9/9/9/9/9/9/9/9/9 b - 1");
  await wait((line) => line === "info string invalid position");
  send("position sfen 4k4/4R4/9/9/9/9/9/9/4K4 b - 1 moves 5b5a");
  await wait((line) => line === "info string invalid position");
  send("position sfen malformed b - 1");
  await wait((line) => line === "info string invalid position");
  send("go mate 1000");
  await wait((line) => line === "info string invalid go or position");
  assert(await wait(terminal) === "checkmate timeout", "invalid position must not reuse earlier position");

  send(`position sfen ${sfen}`);
  send("go movetime 0");
  assert(await wait((line) => line.startsWith("bestmove ")) === "bestmove resign", "zero movetime must not start an infinite search");
  send("go btime 60000");
  assert(await wait((line) => line.startsWith("bestmove ")) === "bestmove resign", "one-sided clock must be rejected");
  send("go wtime 60000");
  assert(await wait((line) => line.startsWith("bestmove ")) === "bestmove resign", "one-sided clock must be rejected");
  // Queue stop behind a command that waits for the current search to finish.
  for (const [barrier, signal] of [
    ["isready", "stop"],
    ["position startpos", "  stop  "],
    ["setoption name MultiPV value 1", "stop"],
    ["isready", "gameover draw"],
  ]) {
    send("position startpos");
    send("go infinite");
    send(barrier);
    send(signal);
    await wait((line) => line.startsWith("bestmove "), 10000);
    if (barrier === "isready") await wait((line) => line === "readyok", 10000);
    send("isready");
    await wait((line) => line === "readyok", 10000);
  }
  send(`position sfen ${sfen}`);
  const clockStarted = Date.now();
  send("go btime 0 wtime 0 byoyomi 1");
  let clockStopped = false;
  await wait((line) => {
    if (line.includes('"status":"user_stop"')) clockStopped = true;
    return line.startsWith("bestmove ");
  }, 10000);
  const clockElapsed = Date.now() - clockStarted;
  report(`CLOCK elapsed_ms=${clockElapsed} watchdog=${clockStopped}`);
  assert(clockStopped || clockElapsed < 80, `clock was ignored (${clockElapsed}ms)`);
  assert(clockElapsed < 2000, `clock response exceeded test limit (${clockElapsed}ms)`);
  send(`position sfen ${sfen}`);
  send("go infinite");
  await wait((line) => line.startsWith("info ") && line.includes(" nodes "));
  send("stop");
  await wait((line) => line.startsWith("bestmove "));
  send(`position sfen ${sfen}`);
  send("go mate infinite");
  await wait((line) => line.startsWith("info ") && line.includes(" nodes "));
  send("stop");
  await wait(terminal, 30000);

  send(`position sfen ${sfen}`);
  send("go infinite");
  await wait((line) => line.startsWith("info ") && line.includes(" nodes "));
  send("go depth 1");
  await new Promise((resolve) => setTimeout(resolve, 20));
  send("stop");
  assert((await wait((line) => line.startsWith("bestmove "))) !== "bestmove resign", "out-of-order go result");
  await wait((line) => line === "info string invalid go or position");
  assert(await wait((line) => line.startsWith("bestmove ")) === "bestmove resign", "unsupported depth result");

  send(`position sfen ${sfen}`);
  send("go infinite");
  await wait((line) => line.startsWith("info ") && line.includes(" nodes "));
  send("gameover draw");
  send("isready");
  await wait((line) => line === "readyok");

  send("setoption name USI_Hash value 2001");
  await wait((line) => line === "info string unsupported or invalid option");
  send("setoption name USI_Hash value 2000");
  send("isready");
  await wait((line) => line === "readyok");
  send(`position sfen ${noMate}`);
  send("go mate 10000");
  assert(await wait(terminal) === "checkmate nomate", "maximum hash result");
  send("setoption name USI_Hash value 32");
  send("setoption name Threads value 5");
  await wait((line) => line === "info string unsupported or invalid option");
  send("setoption name Threads value 4");
  send("isready");
  await wait((line) => line === "readyok");
  send(`position sfen ${noMate}`);
  send("go mate 10000");
  assert(await wait(terminal) === "checkmate nomate", "four-thread result");
  send(`position sfen ${sfen}`);
  send("go mate 10000");
  const parallel = await wait(terminal, 30000);
  assert(parallel.startsWith("checkmate ") && !["checkmate timeout", "checkmate nomate", "checkmate notimplemented"].includes(parallel), `four-thread mate result ${parallel}`);
  send(`position sfen ${sfen}`);
  send("go infinite");
  await wait((line) => line.startsWith("info ") && line.includes(" nodes "));
  send("stop");
  await wait((line) => line.startsWith("bestmove "));
  send(`position sfen ${sfen}`);
  send("go infinite");
  await wait((line) => line.startsWith("info ") && line.includes(" nodes "));
  send("quit\0ignored");
  await wait((line) => line === "info string command rejected");
  lines.length = 0;
  send("quit ");
  await new Promise((resolve) => setTimeout(resolve, 200));
  assert(lines.length === 0, `output after quit: ${lines.join(", ")}`);
  engine.removeMessageListener(receive);
  engine.terminate();
  return "PASS";
}
