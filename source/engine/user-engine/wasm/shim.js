// ShogiHome wasm-engine/1 interface around the USI dispatcher.
var khListeners = new Set();
var khTerminated = false;
var khOriginalPrint = Module["print"];
Module["print"] = function (line) {
  if (khTerminated) return;
  var text = String(line);
  khListeners.forEach(function (listener) { listener(text); });
  if (khOriginalPrint) khOriginalPrint(text);
};
Module["addMessageListener"] = function (listener) { khListeners.add(listener); };
Module["removeMessageListener"] = function (listener) { khListeners.delete(listener); };
Module["postMessage"] = function (command) {
  if (khTerminated) return;
  command = String(command);
  if (command.includes("\0") || command.length > 65536) {
    khListeners.forEach(function (listener) { listener("info string command rejected"); });
    return;
  }
  if (command.trim().split(/\s+/, 1)[0] === "quit") {
    Module["terminate"]();
    return;
  }
  if (!Module.ccall("kh_command", "number", ["string"], [command])) {
    khListeners.forEach(function (listener) { listener("info string command rejected"); });
  }
};
Module["terminate"] = function () {
  if (khTerminated) return;
  khTerminated = true;
  Module.ccall("kh_command", "number", ["string"], ["quit"]);
  khListeners.clear();
  PThread.terminateAllThreads();
};
