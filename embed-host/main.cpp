//ares-embed: runs the N64 core headless behind the Odin64 editor's N64 tab.
//
//  ares-embed [--parallel] [--saves <folder>] <rom.z64> <frames-file>
//
//It reuses ares-test's EmulatorRunner (angrylion software RDP, no window, no GPU) and paces the core to the
//system's refresh rate on this thread. angrylion renders on this thread too unless --parallel is given. Every
//presented frame goes into <frames-file>, which the editor maps:
//
//  u32 magic 'O64F', u32 sequence (odd while a frame is being written), u32 width, u32 height,
//  u32 frames emulated per second x100, 44 bytes reserved, then width*height RGBA8 pixels (max 640x480).
//
//Commands arrive on stdin, one per line; EOF quits:
//  scene <path>   writes the file at path into the ROM's preview mailbox
//  pause | resume | quit
//The ROM's ISViewer log goes to stdout; diagnostics go to stderr.
//
//With --saves, the cartridge's save memory lives in <folder>/<medium>.sav, the medium named as saveMedium() names it
//("eeprom4k", "sram256k", "flashram", ...): read at boot, and written whenever it has changed, checked once a second,
//and at quit, so a launch with the same folder boots with the last one's save. A file of the wrong size is left
//alone until the ROM writes its save. Without --saves, every launch starts with a blank save and keeps none.
//
//The preview mailbox is a 16-byte-aligned block in the ROM's RDRAM, found by its signature, so no ELF is needed:
//
//  16-byte signature "ODIN64-PREVIEW!!", u32 sequence, u32 length, u32 capacity, u32 reserved, then the payload
//
//The ROM sets the capacity; ares-embed writes the payload, then its length, then a new sequence, all through the
//CPU data cache. The ROM must read the mailbox through KSEG0 and never invalidate its lines, since a write to a cached
//line lands only in the cache. The payload is opaque here: what it holds is between the editor and the ROM.

#include "../test-runner/runner.hpp"

#include <nall/main.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

using namespace nall;

namespace {

constexpr u32 FrameMagic = 0x4f363446;  //"O64F"
constexpr u32 HeaderSize = 64;
constexpr u32 MaxWidth = 640, MaxHeight = 480;
constexpr u32 FileSize = HeaderSize + MaxWidth * MaxHeight * 4;

const char MailboxSignature[16] = {'O','D','I','N','6','4','-','P','R','E','V','I','E','W','!','!'};
constexpr u32 MailboxSequence = 16;
constexpr u32 MailboxLength = 20;
constexpr u32 MailboxCapacity = 24;
constexpr u32 MailboxHeader = 32;

std::mutex commandMutex;
std::deque<std::string> commands;

auto readCommands() -> void {
  std::string line;
  char c;
  while(::read(0, &c, 1) == 1) {
    if(c == '\r') continue;
    if(c != '\n') { line += c; continue; }
    std::lock_guard<std::mutex> lock(commandMutex);
    commands.push_back(line);
    line.clear();
  }
  std::lock_guard<std::mutex> lock(commandMutex);
  commands.push_back("quit");
}

auto readWord(u32 address) -> u32 {
  std::vector<u8> bytes;
  if(emulatorRunner.readRdram(address, 4, bytes)) return 0;
  return bytes[0] << 24 | bytes[1] << 16 | bytes[2] << 8 | bytes[3];
}

//physical address of the mailbox, or 0. Scans on 16-byte boundaries, skipping a copy of the signature (such as a
//string literal) whose capacity is zero or runs past the end of RDRAM.
auto findMailbox() -> u32 {
  u32 size = ares::Nintendo64::rdram.ram.size;
  std::vector<u8> block;
  for(u32 address = 16; address + MailboxHeader <= size; address += 16) {
    if(emulatorRunner.readRdram(address, 16, block)) return 0;
    if(memcmp(block.data(), MailboxSignature, 16) != 0) continue;
    u32 capacity = readWord(address + MailboxCapacity);
    if(capacity && capacity <= size - address - MailboxHeader) return address;
  }
  return 0;
}

auto writeWord(u32 address, u32 value) -> void {
  u8 bytes[4] = {(u8)(value >> 24), (u8)(value >> 16), (u8)(value >> 8), (u8)value};
  emulatorRunner.writeRdram(address, bytes, 4);
}

u32 mailbox = 0;
u32 mailboxSequence = 0;

string savePath;
std::vector<u8> savedBytes;

auto loadSave() -> void {
  if(file::exists(savePath)) {
    auto data = file::read(savePath);
    if(auto error = emulatorRunner.writeSave(data.data(), data.size())) {
      print(stderr, "[ares-embed] ignoring ", savePath, ": ", error, "\n");
    }
  }
  emulatorRunner.readSave(savedBytes);
}

//writes the save memory to savePath when it differs from what was last read or written there; a temporary file and a
//rename keep a launch from finding half a save
auto storeSave() -> void {
  if(!savePath) return;
  std::vector<u8> bytes;
  if(emulatorRunner.readSave(bytes) || bytes == savedBytes) return;
  string temporary = {savePath, ".tmp"};
  if(!file::write(temporary, {bytes.data(), bytes.size()}) || ::rename(temporary.data(), savePath.data()) != 0) {
    print(stderr, "[ares-embed] cannot write ", savePath, "\n");
    return;
  }
  savedBytes = bytes;
}

auto pushScene(const string& path) -> void {
  if(!file::exists(path)) { print(stderr, "[ares-embed] cannot read ", path, "\n"); return; }
  auto data = file::read(path);
  if(!mailbox) mailbox = findMailbox();
  if(!mailbox) { print(stderr, "[ares-embed] no preview mailbox in RDRAM; is this a preview ROM?\n"); return; }
  u32 capacity = readWord(mailbox + MailboxCapacity);
  if(data.size() > capacity) {
    print(stderr, "[ares-embed] ", path, " is ", data.size(), " bytes; the mailbox holds ", capacity, "\n");
    return;
  }
  if(auto error = emulatorRunner.writeRdram(mailbox + MailboxHeader, data.data(), data.size())) {
    print(stderr, "[ares-embed] ", error, "\n");
    return;
  }
  writeWord(mailbox + MailboxLength, data.size());
  writeWord(mailbox + MailboxSequence, ++mailboxSequence);
}

}  //namespace

auto nall::main(Arguments arguments) -> void {
  ares::Memory::FixedAllocator::get();
  bool parallel = arguments.take("--parallel");
  string saveFolder;
  arguments.take("--saves", saveFolder);
  string romPath = arguments.take();
  string framesPath = arguments.take();
  if(!romPath || !framesPath) { print(stderr, "usage: ares-embed [--parallel] [--saves <folder>] <rom.z64> <frames-file>\n"); ::exit(2); }

  int fd = ::open(framesPath.data(), O_RDWR | O_CREAT, 0644);
  if(fd < 0 || ::ftruncate(fd, FileSize) != 0) { print(stderr, "[ares-embed] cannot open ", framesPath, "\n"); ::exit(2); }
  auto shared = (u8*)::mmap(nullptr, FileSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if(shared == MAP_FAILED) { print(stderr, "[ares-embed] cannot map ", framesPath, "\n"); ::exit(2); }
  auto header = (std::atomic<u32>*)shared;
  header[0] = FrameMagic;

  string pattern = {Path::temporary(), "ares-embed-XXXXXX"};
  if(!::mkdtemp(pattern.get())) { print(stderr, "[ares-embed] cannot create a work directory\n"); ::exit(2); }
  string workDir = {pattern, "/"};
  mia::setHomeLocation([workDir]() -> string { return workDir; });
  mia::setSaveLocation([workDir]() -> string { return {workDir, "Saves/"}; });
  ares::platform = &emulatorRunner;

  #if defined(ANGRYLION)
  ares::Nintendo64::angrylion.parallel = parallel;
  #endif
  emulatorRunner.homebrewMode = true;
  if(auto error = emulatorRunner.loadRom(romPath)) {
    print(stderr, "[ares-embed] ", error, "\n");
    directory::remove(workDir);
    ::_exit(1);
  }
  if(saveFolder && emulatorRunner.saveMedium() != "none") {
    if(!saveFolder.endsWith("/")) saveFolder.append("/");
    if(!directory::create(saveFolder) && !directory::exists(saveFolder)) {
      print(stderr, "[ares-embed] cannot create ", saveFolder, "; the save will not be kept\n");
    } else {
      savePath = {saveFolder, emulatorRunner.saveMedium(), ".sav"};
      loadSave();
    }
  }
  std::thread(readCommands).detach();

  using clock = std::chrono::steady_clock;
  auto period = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(1.0 / emulatorRunner.refreshRate()));
  auto next = clock::now();
  auto windowStart = clock::now();
  u32 windowFrames = 0, sequence = 0;
  bool paused = false;
  EmulatorRunner::ScreenshotResult frame;

  while(true) {
    std::deque<std::string> pending;
    { std::lock_guard<std::mutex> lock(commandMutex); pending.swap(commands); }
    for(auto& command : pending) {
      if(command == "quit") {
        storeSave();
        emulatorRunner.closeRom();
        directory::remove(workDir);
        fflush(stdout);
        ::_exit(0);  //the stdin reader may still hold the command queue, so skip static destructors
      }
      else if(command == "pause") paused = true;
      else if(command == "resume") { paused = false; next = clock::now(); }
      else if(command.rfind("scene ", 0) == 0) pushScene(command.substr(6).c_str());
      else print(stderr, "[ares-embed] unknown command: ", command.c_str(), "\n");
    }
    if(paused) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }

    emulatorRunner.runFrames(1);
    if(emulatorRunner.screenshot(frame, false) == "" && frame.width <= MaxWidth && frame.height <= MaxHeight) {
      header[1].store(++sequence, std::memory_order_relaxed);  //odd: writing
      std::atomic_thread_fence(std::memory_order_release);    //keeps the pixels from becoming visible before it
      header[2].store(frame.width, std::memory_order_relaxed);
      header[3].store(frame.height, std::memory_order_relaxed);
      memcpy(shared + HeaderSize, frame.rgba.data(), frame.rgba.size());
      header[1].store(++sequence, std::memory_order_release);  //even: complete
    }

    windowFrames++;
    auto now = clock::now();
    if(now - windowStart >= std::chrono::seconds(1)) {
      double fps = windowFrames / std::chrono::duration<double>(now - windowStart).count();
      header[4] = (u32)(fps * 100);
      windowStart = now;
      windowFrames = 0;
      storeSave();
    }
    next += period;
    if(next > now) std::this_thread::sleep_until(next);
    else next = now;  //behind: run flat out rather than bursting to catch up
  }
}
