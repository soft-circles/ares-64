//CPU execution trace for offline instruction-cache analysis (see ExecTrace in
//cpu.hpp). While active, every executed instruction is announced from the
//instruction prologue and every icache fill from Line::fill (via
//profileCacheFill). The interpreter always runs the prologue; the recompiler
//runs a second copy of each block while tracing, which calls the prologue and
//announces its inline refills but charges cycles exactly as the block does
//(Recompiler::hookedCode), so a traced run keeps an untraced run's timing.
//
//File layout, all little-endian:
//  header   "P64XTRC1", u32 version, u32 header bytes, u32 line count (512),
//           u32 flags (bit 0: recompiler enabled, 1: keepLast, 2: PC range,
//           3: cycle window), u64 CPU cycles at start,
//           u32 per icache line: physical address of its content (~0 = invalid)
//  records  u32 a, u32 b, u32 typeAndCount (type in the top 4 bits)
//Sequential KSEG0 instructions fold into [first, end) range records, and a range
//repeated back to back (a tight loop) folds into a single record's count.
//
//Options narrow what is recorded: a PC range keeps the instructions inside it
//and the fills of the lines it covers, a cycle window keeps what runs between
//two CPU cycle counts, and keepLast holds only the newest records in memory and
//writes them at stop, so a hang's last instructions survive any run length.

auto CPU::ExecTrace::start(const string& path, const Options& opts) -> string {
  if(file) return "a CPU trace is already active; call cpuTraceStop first";
  if(opts.pcTo && (opts.pcFrom >= opts.pcTo || opts.pcTo > 0x1'0000'0000ull)) {
    return "the PC range needs pcFrom < pcTo <= 0x100000000";
  }
  if(!opts.pcTo && opts.pcFrom) return "pcFrom needs pcTo";
  if(opts.cycleTo && opts.cycleFrom >= opts.cycleTo) return "the cycle window needs cycleFrom < cycleTo";
  if(opts.keepLast && opts.maxBytes) return "keepLast and maxBytes exclude each other";
  if(opts.keepLast && opts.keepLast < 12) return "keepLast must hold at least one 12-byte record";
  if(opts.keepLast > maxKeepLast) return "keepLast must be at most 1 GiB";
  ring.assign(opts.keepLast / 12 * 12, 0);
  file = std::fopen(path.data(), "wb");
  if(!file) {
    ring = {};
    return {"cannot open CPU trace file: ", path};
  }
  buffer.clear();
  buffer.reserve(bufferBytes + 12);
  stats = {};
  failed = false;
  options = opts;
  maxBytes = opts.maxBytes;
  ringNext = 0;
  ringUsed = 0;
  runOpen = false;
  pendingCount = 0;
  uncachedRun = 0;
  startHits = cpu.profile.icacheHits;
  startMisses = cpu.profile.icacheMisses;

  auto put32 = [&](u32 value) { for(u32 i : range(4)) buffer.push_back(u8(value >> i * 8)); };
  for(char c : {'P', '6', '4', 'X', 'T', 'R', 'C', '1'}) buffer.push_back((u8)c);
  put32(version);
  put32(headerBytes);
  put32(512);
  u32 flags = Accuracy::CPU::Recompiler && cpu.recompiler.enabled ? FlagRecompiler : 0;
  if(opts.keepLast) flags |= FlagKeepLast;
  if(opts.pcTo) flags |= FlagPcRange;
  if(opts.cycleFrom || opts.cycleTo) flags |= FlagCycles;
  put32(flags);
  put32(u32(cpu.profile.cpuCycles));
  put32(u32(u64(cpu.profile.cpuCycles) >> 32));
  //the cache content the trace starts from, so a replay begins in the same state
  for(auto& line : cpu.icache.lines) {
    put32(line.valid() ? (line.tagKey & ~0x0000'0fffu) | line.index : ~0u);
  }
  stats.bytes = buffer.size();
  cpu.updatePrologueHook();
  return {};
}

auto CPU::ExecTrace::stop(Stats& out) -> string {
  if(!file) return "no CPU trace active; call cpuTraceStart first";
  flushAll();
  if(!ring.empty()) {
    //oldest first: once the ring wrapped, its oldest record sits at ringNext
    u64 from = ringUsed == ring.size() ? ringNext : 0;
    writeBuffer();
    if(ringUsed == ring.size() && from) {
      if(std::fwrite(ring.data() + from, 1, ring.size() - from, file) != ring.size() - from) failed = true;
      if(std::fwrite(ring.data(), 1, from, file) != from) failed = true;
    } else if(std::fwrite(ring.data(), 1, ringUsed, file) != ringUsed) {
      failed = true;
    }
    stats.records = ringUsed / 12;
    ring = {};
  }
  //totals are written even past maxBytes, so a reader can tell a complete file
  //from a truncated one
  bool truncated = stats.truncated;
  stats.truncated = false;
  maxBytes = 0;
  put(u32(stats.instructions), u32(stats.instructions >> 32), RecordTotals << 28 | TotalInstructions);
  put(u32(stats.fills), u32(stats.fills >> 32), RecordTotals << 28 | TotalFills);
  put(u32(truncated) | u32(stats.dropped > 0) << 1, u32(stats.frames), RecordTotals << 28 | TotalFlags);
  stats.truncated = truncated;
  writeBuffer();
  if(std::fclose(file)) failed = true;
  file = nullptr;
  cpu.updatePrologueHook();
  stats.icacheHits = cpu.profile.icacheHits - startHits;
  stats.icacheMisses = cpu.profile.icacheMisses - startMisses;
  out = stats;
  if(failed) return "error while writing the CPU trace file";
  return {};
}

auto CPU::ExecTrace::onInstruction(u64 address) -> void {
  u32 pc = (u32)address;
  if((options.pcTo && (pc < options.pcFrom || pc >= options.pcTo)) || !inWindow()) {
    closeRun();
    stats.skipped++;
    return;
  }
  //only KSEG0 (0x80000000-0x9fffffff) executes through the cache
  if((pc >> 29) != 4) {
    closeRun();
    uncachedRun++;
    stats.uncached++;
    return;
  }
  stats.instructions++;
  if(runOpen && pc == runEnd) {
    runEnd = pc + 4;
    return;
  }
  closeRun();
  flushUncached();
  runStart = pc;
  runEnd = pc + 4;
  runOpen = true;
}

auto CPU::ExecTrace::onIcacheFill(u32 lineAddress) -> void {
  if(!lineInRange(lineAddress) || !inWindow()) return;
  stats.fills++;
  //The interpreter fetches (and fills) before it announces an instruction, the
  //recompiler announces first and checks the line afterwards. An instruction
  //already announced from the line being filled belongs behind the fill, which
  //makes both executors serialize the same order.
  bool moved = runOpen && ((runEnd - 4) & 0x1fff'ffe0u) == lineAddress;
  u32 movedPc = runEnd - 4;
  if(moved) {
    runEnd = movedPc;
    if(runEnd == runStart) runOpen = false;
  }
  flushAll();
  put(lineAddress, 0, RecordFill << 28);
  if(moved) {
    runStart = movedPc;
    runEnd = movedPc + 4;
    runOpen = true;
  }
}

auto CPU::ExecTrace::onFrame(u64 frame) -> void {
  if(!file) return;
  flushAll();
  stats.frames++;
  put(u32(frame), u32(cpu.profile.cpuCycles), RecordFrame << 28);
}

auto CPU::ExecTrace::onPower() -> void {
  if(!file) return;
  flushAll();
  put(0, 0, RecordReset << 28);
}

auto CPU::ExecTrace::closeRun() -> void {
  if(!runOpen) return;
  runOpen = false;
  if(pendingCount && pendingStart == runStart && pendingEnd == runEnd && pendingCount < countMask) {
    pendingCount++;
    return;
  }
  flushPendingRange();
  pendingStart = runStart;
  pendingEnd = runEnd;
  pendingCount = 1;
}

auto CPU::ExecTrace::flushPendingRange() -> void {
  if(!pendingCount) return;
  put(pendingStart, pendingEnd, RecordRange << 28 | pendingCount);
  pendingCount = 0;
}

auto CPU::ExecTrace::flushUncached() -> void {
  if(!uncachedRun) return;
  flushPendingRange();  //the held-back range ran before these instructions
  put(uncachedRun, 0, RecordUncached << 28);
  uncachedRun = 0;
}

auto CPU::ExecTrace::flushAll() -> void {
  closeRun();
  flushPendingRange();
  flushUncached();
}

auto CPU::ExecTrace::put(u32 a, u32 b, u32 typeAndCount) -> void {
  if(!ring.empty()) {
    if(ringUsed == ring.size()) stats.dropped++;
    for(u32 value : {a, b, typeAndCount}) {
      for(u32 i : range(4)) ring[ringNext++] = u8(value >> i * 8);
    }
    if(ringNext == ring.size()) ringNext = 0;
    ringUsed = min(ringUsed + 12, (u64)ring.size());
    stats.bytes = headerBytes + ringUsed;
    return;
  }
  if(stats.truncated) return;
  if(maxBytes && stats.bytes + 12 > maxBytes) {
    stats.truncated = true;
    return;
  }
  for(u32 value : {a, b, typeAndCount}) {
    for(u32 i : range(4)) buffer.push_back(u8(value >> i * 8));
  }
  stats.bytes += 12;
  stats.records++;
  if(buffer.size() >= bufferBytes) writeBuffer();
}

auto CPU::ExecTrace::writeBuffer() -> void {
  if(buffer.empty()) return;
  if(std::fwrite(buffer.data(), 1, buffer.size(), file) != buffer.size()) failed = true;
  buffer.clear();
}

//the CPU cycle count now: profile.cpuCycles plus the clocks not yet folded in,
//those a recompiled block still defers included (CPU::recompiledPrologue)
auto CPU::ExecTrace::inWindow() const -> bool {
  if(!options.cycleFrom && !options.cycleTo) return true;
  u64 now = cpu.profile.cpuCycles + cpu.pendingCount();
  return now >= options.cycleFrom && (!options.cycleTo || now < options.cycleTo);
}

//a fill belongs to the PC range when its 32-byte line overlaps the range's
//physical addresses (KSEG0 and KSEG1 map to physical by dropping the top bits)
auto CPU::ExecTrace::lineInRange(u32 lineAddress) const -> bool {
  if(!options.pcTo) return true;
  u64 from = options.pcFrom & 0x1fff'ffffu;
  u64 to = from + (options.pcTo - options.pcFrom);
  return lineAddress < to && lineAddress + 32 > from;
}
