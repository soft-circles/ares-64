// Runs a ROM, traced in the given frame windows, and writes its CPU counters after every frame and its whole
// log to <out>.txt. trace-timing.sh runs it and compares the files.
//   ares-test tests/trace-timing.js <rom.z64> <out> <frames> [<from>-<to>...]
const [rom, out, framesArg, ...windowArgs] = ares.args;
const frames = Number(framesArg);
if (!(frames > 0)) throw new Error("usage: trace-timing.js <rom.z64> <out> <frames> [<from>-<to>...]");
const windows = windowArgs.map((arg) => arg.split("-").map(Number));

ares.setHomebrew(true);
ares.setRenderer("angrylion");
ares.loadRom(rom);
ares.resume();

const counters = [];
let before = null;
for (let frame = 0; frame < frames; frame++) {
  if (windows.some(([from]) => from === frame)) {
    before = ares.cpuCacheStats();
    ares.cpuTraceStart(out + ".xtrace");
  }
  ares.waitFrames(1);
  const now = ares.cpuCacheStats();
  counters.push(`${frame} ${JSON.stringify(now)}`);
  if (!windows.some(([, to]) => to === frame + 1)) continue;
  const stats = ares.cpuTraceStop();
  if (stats.instructions + stats.uncached !== now.instructions - before.instructions)
    throw new Error("the trace missed instructions: " + JSON.stringify(stats));
  if (stats.fills !== now.icacheMisses - before.icacheMisses)
    throw new Error("the trace missed icache fills: " + JSON.stringify(stats));
}
ares.writeFile(out + ".txt", counters.join("\n") + "\n" + ares.log());
