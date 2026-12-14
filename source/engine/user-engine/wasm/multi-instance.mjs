// Check that separately instantiated modules do not share commands or lifetime.
export async function runMultiInstance(createEngine, report) {
  const engines = [];
  const channels = [];
  const makeChannel = (engine, name) => {
    const lines = [];
    let wake = () => {};
    let closed = false;
    const listener = (line) => { lines.push(line); wake(); };
    engine.addMessageListener(listener);
    return {
      send(line) { report(`${name} > ${line}`); engine.postMessage(line); },
      async wait(predicate, timeout = 30000) {
        const deadline = Date.now() + timeout;
        while (Date.now() < deadline) {
          if (closed) throw new Error(`${name}: channel closed`);
          while (lines.length) {
            const line = lines.shift();
            if (!line.startsWith("info ") || line.startsWith("info string invalid")) report(`${name} < ${line}`);
            if (line.startsWith("Error!")) throw new Error(`${name}: ${line}`);
            if (predicate(line)) return line;
          }
          await new Promise((resolve) => {
            const timer = setTimeout(resolve, Math.min(50, Math.max(1, deadline - Date.now())));
            wake = () => { clearTimeout(timer); resolve(); };
          });
        }
        throw new Error(`${name}: timed out waiting for output`);
      },
      async expectRunning(duration) {
        const deadline = Date.now() + duration;
        const checkPending = () => {
          while (lines.length) {
            const line = lines.shift();
            if (line.startsWith("bestmove ") || line === "checkmate" || line.startsWith("checkmate "))
              throw new Error(`${name}: stopped unexpectedly: ${line}`);
            if (line.startsWith("Error!")) throw new Error(`${name}: ${line}`);
          }
        };
        while (Date.now() < deadline) {
          if (closed) throw new Error(`${name}: channel closed`);
          checkPending();
          await new Promise((resolve) => {
            const timer = setTimeout(resolve, Math.min(25, Math.max(1, deadline - Date.now())));
            wake = () => { clearTimeout(timer); resolve(); };
          });
        }
        checkPending();
      },
      remove() { closed = true; engine.removeMessageListener(listener); wake(); },
    };
  };
  const assert = (condition, message) => { if (!condition) throw new Error(message); };
  const mate = (line) => line === "checkmate" || line.startsWith("checkmate ");
  const noMate = "4k4/9/9/9/9/9/9/9/4K4 b - 1";
  const search = "9/5+B3/1S7/p8/k8/9/2G6/9/9 b 2Rb3g3s4n4l17p 1";
  try {
    for (const name of ["A", "B"]) {
      const engine = await createEngine();
      engines.push(engine);
      channels.push(makeChannel(engine, name));
    }
    const [a, b] = channels;
    a.send("usi"); b.send("usi");
    await Promise.all([a.wait((line) => line === "usiok"), b.wait((line) => line === "usiok")]);
    a.send("setoption name USI_Hash value 16");
    b.send("setoption name USI_Hash value 32");
    a.send("isready"); b.send("isready");
    await Promise.all([a.wait((line) => line === "readyok"), b.wait((line) => line === "readyok")]);

    a.send("position sfen 8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1 moves G*2b");
    b.send(`position sfen ${noMate}`);
    a.send("go mate 10000"); b.send("go mate 10000");
    const [zero, none] = await Promise.all([a.wait(mate), b.wait(mate)]);
    assert(zero === "checkmate", `A: expected zero-ply mate, got ${zero}`);
    assert(none === "checkmate nomate", `B: expected no mate, got ${none}`);

    a.send(`position sfen ${search}`); b.send(`position sfen ${search}`);
    a.send("go infinite"); b.send("go infinite");
    await Promise.all([
      a.wait((line) => line.startsWith("info ") && line.includes(" nodes ")),
      b.wait((line) => line.startsWith("info ") && line.includes(" nodes ")),
    ]);
    a.send("stop");
    assert(await a.wait((line) => line.startsWith("bestmove ")) !== "bestmove resign", "A: unexpected stop result");
    await b.expectRunning(250);
    report("B remained running after A stop");
    a.remove();
    engines[0].terminate();
    await b.expectRunning(250);
    report("B remained running after A termination");
    b.send("stop");
    const best = await b.wait((line) => line.startsWith("bestmove "));
    assert(best !== "bestmove resign", `B: unexpected stop result ${best}`);
    b.send(`position sfen ${noMate}`);
    b.send("go mate 10000");
    assert(await b.wait(mate) === "checkmate nomate", "B: unusable after A terminated");
    return "PASS";
  } finally {
    for (const channel of channels) channel.remove();
    for (const engine of engines) engine.terminate();
  }
}
