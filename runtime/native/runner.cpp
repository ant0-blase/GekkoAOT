// SPDX-License-Identifier: GPL-3.0-or-later
#include "native/runtime.h"
#include "perf/latency.h"
#include "perf/capture_session.h"
#include "perf/native_samples.h"
#include "native/sdk_autoresolver.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#if defined(__linux__)
#include <sched.h>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
// Win32 macros that collide with GekkoAOT names (SDK services, file helpers).
#undef SendMessage
#undef ReplaceFile
#undef near
#undef far
#endif

namespace {

// Hybrid CPUs: left alone, the scheduler kept the emulated CPU, GX and render
// threads on the low-power E-cores (Lunar Lake: 3.7 vs 4.7 GHz), where the
// main thread of Star Fox Adventures nearly saturated a core. Called before
// any thread exists, so every runtime thread inherits the performance cores.
// GEKKOAOT_PCORE_AFFINITY=0 leaves scheduling to the OS.
void PreferPerformanceCores() {
  if (const char* value = std::getenv("GEKKOAOT_PCORE_AFFINITY"); value && value[0] == '0') return;
#if defined(__linux__)
  // Intel hybrid parts list their performance cores here, e.g. "0-3".
  std::ifstream file("/sys/devices/cpu_core/cpus");
  std::string list;
  if (!file || !std::getline(file, list) || list.empty()) return;
  cpu_set_t set;
  CPU_ZERO(&set);
  std::string_view rest(list);
  while (!rest.empty()) {
    const auto comma = rest.find(',');
    const auto range = rest.substr(0, comma);
    rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
    unsigned first = 0, last = 0;
    const auto dash = range.find('-');
    const auto head = range.substr(0, dash);
    if (std::from_chars(head.data(), head.data() + head.size(), first).ec != std::errc{}) return;
    last = first;
    if (dash != std::string_view::npos) {
      const auto tail = range.substr(dash + 1);
      if (std::from_chars(tail.data(), tail.data() + tail.size(), last).ec != std::errc{}) return;
    }
    for (unsigned cpu = first; cpu <= last && cpu < CPU_SETSIZE; ++cpu) CPU_SET(cpu, &set);
  }
  if (CPU_COUNT(&set) < 2) return;
  if (sched_setaffinity(0, sizeof(set), &set) == 0)
    std::fprintf(stderr, "GEKKOAOT_PCORE_AFFINITY_V369=1 cpus=%s\n", list.c_str());
#elif defined(_WIN32)
  // Opting out of EcoQoS is how a Windows process asks for the P-cores.
  PROCESS_POWER_THROTTLING_STATE state{};
  state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
  state.StateMask = 0;
  if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state)))
    std::fprintf(stderr, "GEKKOAOT_PCORE_AFFINITY_V369=1 policy=no-ecoqos\n");
#endif
}

struct Options {
  std::filesystem::path module;
  std::filesystem::path dol;
  std::filesystem::path boot_bin;
  std::filesystem::path fst_bin;
  std::filesystem::path bi2_bin;
  std::filesystem::path disc_image;
  std::filesystem::path native_gx_bridge;
  std::filesystem::path cheats;
  std::filesystem::path texture_pack;
  std::filesystem::path texture_pack_list;
  std::filesystem::path sdk_manifest;
  std::filesystem::path emit_sdk_manifest;
  std::filesystem::path emit_camera_manifest;
  std::filesystem::path emit_renderer_manifest;
  std::filesystem::path stop_file;
  std::filesystem::path snapshot_file;
  std::vector<std::filesystem::path> secondary_modules;
  std::string game_id;
  GekkoAOT::Native::GameCubeBootConfig::VideoMode video_mode =
      GekkoAOT::Native::GameCubeBootConfig::VideoMode::Auto;
  std::uint64_t dispatch_limit = 0; // 0 = unlimited; use --dispatch-limit for diagnostics/tests
  bool mem2 = false;
  bool probe_module = false;
  bool native_only = false;
  std::vector<std::pair<GekkoAOT::NativeOS::Kind, std::uint32_t>> os_hooks;
  std::vector<std::pair<GekkoAOT::Native::SimpleHleKind, std::uint32_t>> simple_hooks;
};

// Bounded read-only snapshot at a stop/failure, never in the dispatch hot path.
// Thread fields use the same retail SDK ABI as NativeOS; a wait source is not
// inferred merely from a queue address.
void PrintRuntimeSnapshot(const GekkoAOT::Native::HostRuntime& runtime) {
  const auto& cpu = runtime.Cpu();
  const auto& memory = runtime.Memory();
  const auto& cp = runtime.CommandProcessor();
  const auto& vi = runtime.VideoInterface();
  const auto& dsp = runtime.DspInterface();
  const auto& di = runtime.DiscInterface();
  const auto word = [&](std::uint32_t address) {
    std::uint32_t value = 0;
    memory.Read32(address, &value);
    return value;
  };
  std::cout << "GEKKOAOT_FINAL_CPU_V96=1" << std::hex
            << " pc=" << cpu.pc << " lr=" << cpu.lr << " cr=" << cpu.cr
            << " ctr=" << cpu.ctr << " msr=" << cpu.msr
            << " dar=" << cpu.dar << " dsisr=" << cpu.dsisr << " timebase=" << cpu.timebase;
  for (unsigned i = 0; i < 32; ++i)
    std::cout << " r" << std::dec << i << "=" << std::hex << cpu.gpr[i];
  std::cout << "\nGEKKOAOT_SNAPSHOT_FPU fpscr=" << cpu.fpscr;
  for (unsigned i = 0; i < 32; ++i) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &cpu.fpr[i], sizeof(bits));
    std::cout << " f" << std::dec << i << "=" << std::hex << bits;
  }
  std::cout << "\nGEKKOAOT_FINAL_CP_V96=1 base=" << cp.FifoBase()
            << " end=" << cp.FifoEnd() << " read=" << cp.FifoReadPointer()
            << " write=" << cp.FifoWritePointer() << " distance=" << cp.FifoReadWriteDistance()
            << " breakpoint=" << cp.FifoBreakpoint() << " control=" << cp.Control()
            << " status=" << cp.Status() << " irq=" << cp.InterruptPending()
            << " high_watermark=" << cp.FifoHiWatermark()
            << " low_watermark=" << cp.FifoLoWatermark()
            << " pi_write=" << runtime.ProcessorInterface().FifoWritePointer()
            << "\nGEKKOAOT_SNAPSHOT_PE token=" << runtime.PixelEngine().Token()
            << " token_irq=" << runtime.PixelEngine().TokenInterruptPending()
            << " finish_irq=" << runtime.PixelEngine().FinishInterruptPending()
            << " pi_cause=" << runtime.ProcessorInterface().InterruptCauseValue()
            << " pi_mask=" << runtime.ProcessorInterface().InterruptMaskValue();
  std::uint64_t beam = 0;
  vi.Read(0xcc00202cu, 4, &beam);
  std::cout << "\nGEKKOAOT_FINAL_VI_V96=1 beam=" << beam
            << " halfline=" << vi.HalfLineCount() << " irq=" << vi.InterruptPending()
            << " top=" << vi.XfbAddressTop() << " bottom=" << vi.XfbAddressBottom()
            << std::dec << " width=" << vi.XfbWidthPixels()
            << " stride=" << vi.XfbStrideBytes() << " field_height=" << vi.XfbFieldHeight();
  std::cout << "\nGEKKOAOT_SNAPSHOT_DSP control=" << std::hex << dsp.Control()
            << " cpu_mail=" << dsp.CpuMailbox() << " dsp_mail=" << dsp.DspMailbox()
            << " pending=" << dsp.DspMailboxPending()
            << " bootstrap=" << dsp.SdkBootstrapCompleted()
            << " loader_stage=" << unsigned(dsp.SdkTaskLoaderStage())
            << " ax=" << dsp.NativeAxHleActive() << " jaudio=" << dsp.NativeJAudioHleActive()
            << " core_pc=" << dsp.NativeCorePc()
            << " aid_ctl=" << dsp.AudioDmaControl() << std::dec
            << " aid_debt_blocks=" << dsp.AudioDmaPendingBlocks()
            << " aid_irqs=" << dsp.AidInterruptCount() << std::hex
            << "\nGEKKOAOT_SNAPSHOT_DI status=" << di.Status() << " control=" << di.DMAControl()
            << " opcode=" << unsigned(di.LastOpcode()) << " error=" << di.LastError()
            << " dma=" << di.DMAAddress() << " remaining=" << di.DMALength()
            << " sequence=" << std::dec << di.CommandSequence();
  const auto& si = runtime.SerialInterface();
  std::cout << "\nGEKKOAOT_SNAPSHOT_SI poll=" << std::hex << si.PollRegister()
            << " csr=" << si.CommunicationCSR() << " status=" << si.StatusRegister()
            << " irq=" << si.InterruptPending()
            << " transfer_cycles=" << std::dec << si.CyclesUntilTransfer();
  const auto current = word(0x800000e4u);
  std::cout << "\nGEKKOAOT_FINAL_OS_V96=1" << std::hex
            << " current=" << current << " context=" << word(0x800000d4u)
            << " active_head=" << word(0x800000dcu) << " wake_source=unresolved\n";
  std::array<std::uint32_t, 16> seen{};
  auto thread = word(0x800000dcu);
  if (!thread) thread = current;
  for (unsigned n = 0; thread && n < seen.size(); ++n) {
    if (std::find(seen.begin(), seen.end(), thread) != seen.end()) break;
    seen[n] = thread;
    if (!memory.Resolve(thread, 0x30cu)) {
      std::cout << "GEKKOAOT_FINAL_THREAD_V96=1 address=" << thread << " mapped=0\n";
      break;
    }
    std::uint16_t state = 0;
    memory.Read16(thread + 0x2c8u, &state);
    const auto queue = word(thread + 0x2dcu);
    const auto mutex = word(thread + 0x2f0u);
    std::cout << "GEKKOAOT_FINAL_THREAD_V96=1 address=" << thread
              << " state=" << state << " suspend=" << word(thread + 0x2ccu)
              << " priority=" << word(thread + 0x2d0u) << " queue=" << queue
              << " mutex=" << mutex << " saved_pc=" << word(thread + 0x198u)
              << " saved_lr=" << word(thread + 0x84u);
    if (queue && memory.Resolve(queue, 8))
      std::cout << " queue_head=" << word(queue) << " queue_tail=" << word(queue + 4u);
    if (mutex && memory.Resolve(mutex, 16))
      std::cout << " mutex_owner=" << word(mutex + 8u) << " mutex_count=" << word(mutex + 12u);
    std::cout << "\n";
    thread = word(thread + 0x2fcu);
  }
  std::cout << std::dec;
}

void Usage(const char* argv0) {
  std::cerr
      << "usage: " << argv0 << " --module MODULE [--dol main.dol] [options]\n"
      << "  --game-id ID             validate six-character game ID\n"
      << "  --boot-bin FILE          initialize GameCube low-memory/CPU boot state\n"
      << "  --fst-bin FILE           load apploader FST metadata into high MEM1\n"
      << "  --bi2-bin FILE           load BI2 and publish 0x800000F4 boot pointer\n"
      << "  --disc-image FILE        attach GameCube media through native nod/DI\n"
      << "  --video-mode MODE        auto, ntsc or pal (default: auto)\n"
      << "  --native-gx-bridge FILE  dlopen Native GX/Aurora renderer plugin\n"
      << "  --cheats FILE            enable data-only Gecko codes (00/02/04/06)\n"
      << "  --texture-pack DIRECTORY register PNG/DDS pack with AuroraGX\n"
      << "  --texture-pack-list FILE enabled pack directories, one per line\n"
      << "  --native-only            reject untranslated LC/MI/EXI/CARD/AI/SI/DI hardware operations\n"
      << "  --sdk-manifest FILE      load build-time resolved native SDK/HLE hooks\n"
      << "  --emit-sdk-manifest FILE resolve SDK/HLE hooks, write manifest and exit\n"
      << "  --emit-camera-manifest FILE prove camera consumers, write manifest and exit\n"
      << "  --emit-renderer-manifest FILE prove camera and GX leaf services, write manifest and exit\n"
      << "  --stop-file FILE          poll for a graceful stop request between native slices\n"
      << "  --snapshot-file FILE      consume a request and dump device/thread state and FILE.mem1.bin\n"
      << "  --secondary-module FILE  load native REL/overlay side module (repeatable)\n"
      << "  --dispatch-limit N       stop after N native dispatches (0 = unlimited, default)\n"
      << "  --mem2                   allocate 64 MiB MEM2\n"
      << "  --probe-module           validate ABI/module and exit\n"
      << "  --os-hook NAME=ADDRESS   register native OS HLE entrypoint\n"
      << "  --hle-hook NAME=ADDRESS  register time/libc SDK HLE entrypoint\n";
}

std::optional<std::uint64_t> ParseInteger(std::string_view text) {
  std::uint64_t value = 0;
  int base = 10;
  if (text.starts_with("0x") || text.starts_with("0X")) {
    text.remove_prefix(2);
    base = 16;
  }
  if (text.empty()) return std::nullopt;
  const auto [ptr, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
  if (error != std::errc{} || ptr != text.data() + text.size()) return std::nullopt;
  return value;
}

std::optional<GekkoAOT::NativeOS::Kind> ParseOsKind(std::string_view name) {
#define GEKKOAOT_OS_KIND(x) if (name == GekkoAOT::NativeOS::Name(GekkoAOT::NativeOS::Kind::x)) return GekkoAOT::NativeOS::Kind::x
  GEKKOAOT_OS_KIND(InitThreadQueue); GEKKOAOT_OS_KIND(GetCurrentThread);
  GEKKOAOT_OS_KIND(IsThreadTerminated); GEKKOAOT_OS_KIND(DisableScheduler);
  GEKKOAOT_OS_KIND(EnableScheduler); GEKKOAOT_OS_KIND(YieldThread);
  GEKKOAOT_OS_KIND(CreateThread); GEKKOAOT_OS_KIND(ExitThread);
  GEKKOAOT_OS_KIND(CancelThread); GEKKOAOT_OS_KIND(JoinThread);
  GEKKOAOT_OS_KIND(DetachThread); GEKKOAOT_OS_KIND(ResumeThread);
  GEKKOAOT_OS_KIND(SuspendThread); GEKKOAOT_OS_KIND(SleepThread);
  GEKKOAOT_OS_KIND(WakeupThread); GEKKOAOT_OS_KIND(GetThreadPriority);
  GEKKOAOT_OS_KIND(SaveContext); GEKKOAOT_OS_KIND(LoadContext);
  GEKKOAOT_OS_KIND(ClearContext); GEKKOAOT_OS_KIND(InitContext);
  GEKKOAOT_OS_KIND(GetCurrentContext); GEKKOAOT_OS_KIND(SetCurrentContext);
  GEKKOAOT_OS_KIND(LoadFpuContext); GEKKOAOT_OS_KIND(SaveFpuContext);
  GEKKOAOT_OS_KIND(FillFpuContext); GEKKOAOT_OS_KIND(GetStackPointer);
  GEKKOAOT_OS_KIND(SwitchStack);
  GEKKOAOT_OS_KIND(InitMutex); GEKKOAOT_OS_KIND(LockMutex);
  GEKKOAOT_OS_KIND(UnlockMutex); GEKKOAOT_OS_KIND(TryLockMutex);
  GEKKOAOT_OS_KIND(InitCond); GEKKOAOT_OS_KIND(WaitCond); GEKKOAOT_OS_KIND(SignalCond);
  GEKKOAOT_OS_KIND(InitMessageQueue); GEKKOAOT_OS_KIND(SendMessage);
  GEKKOAOT_OS_KIND(ReceiveMessage); GEKKOAOT_OS_KIND(JamMessage);
  GEKKOAOT_OS_KIND(InitAlarm); GEKKOAOT_OS_KIND(CreateAlarm); GEKKOAOT_OS_KIND(SetAlarm);
  GEKKOAOT_OS_KIND(SetAbsAlarm); GEKKOAOT_OS_KIND(SetPeriodicAlarm);
  GEKKOAOT_OS_KIND(CancelAlarm); GEKKOAOT_OS_KIND(CheckAlarmQueue);
  GEKKOAOT_OS_KIND(DisableInterrupts); GEKKOAOT_OS_KIND(EnableInterrupts);
  GEKKOAOT_OS_KIND(RestoreInterrupts);
#undef GEKKOAOT_OS_KIND
  return std::nullopt;
}

template<class Kind>
bool ParseHook(std::string_view value, std::optional<Kind> (*kind_parser)(std::string_view),
               std::vector<std::pair<Kind, std::uint32_t>>& out) {
  const auto eq = value.find('=');
  if (eq == std::string_view::npos) return false;
  auto kind = kind_parser(value.substr(0, eq));
  auto address = ParseInteger(value.substr(eq + 1));
  if (!kind || !address || *address > 0xffffffffull || *address == 0) return false;
  out.emplace_back(*kind, static_cast<std::uint32_t>(*address));
  return true;
}

std::optional<GekkoAOT::Native::SimpleHleKind> ParseSimpleKind(std::string_view name) {
  using Kind = GekkoAOT::Native::SimpleHleKind;
  if (name == "OSGetTime") return Kind::OsGetTime;
  if (name == "OSGetTick") return Kind::OsGetTick;
  if (name == "memcpy" || name == "__memcpy") return Kind::Memcpy;
  if (name == "memmove") return Kind::Memmove;
  if (name == "memset" || name == "__memset") return Kind::Memset;
  if (name == "memcmp") return Kind::Memcmp;
  if (name == "bzero") return Kind::Bzero;
  return std::nullopt;
}

std::optional<GekkoAOT::Native::GameCubeBootConfig::VideoMode>
ParseVideoMode(std::string_view name) {
  using Mode = GekkoAOT::Native::GameCubeBootConfig::VideoMode;
  if (name == "auto") return Mode::Auto;
  if (name == "ntsc") return Mode::Ntsc;
  if (name == "pal") return Mode::Pal;
  return std::nullopt;
}

std::string EscapeForLog(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    switch (ch) {
    case '\\': out += "\\\\"; break;
    case '"': out += "\\\""; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    default: out.push_back(ch); break;
    }
  }
  return out;
}


std::optional<Options> ParseOptions(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    const auto next = [&]() -> std::optional<std::string_view> {
      if (i + 1 >= argc) return std::nullopt;
      return std::string_view(argv[++i]);
    };
    if (arg == "--module") { auto v = next(); if (!v) return {}; options.module = *v; }
    else if (arg == "--dol") { auto v = next(); if (!v) return {}; options.dol = *v; }
    else if (arg == "--boot-bin") { auto v = next(); if (!v) return {}; options.boot_bin = *v; }
    else if (arg == "--fst-bin") { auto v = next(); if (!v) return {}; options.fst_bin = *v; }
    else if (arg == "--bi2-bin") { auto v = next(); if (!v) return {}; options.bi2_bin = *v; }
    else if (arg == "--disc-image") { auto v = next(); if (!v) return {}; options.disc_image = *v; }
    else if (arg == "--game-id") { auto v = next(); if (!v) return {}; options.game_id = *v; }
    else if (arg == "--native-gx-bridge") { auto v = next(); if (!v) return {}; options.native_gx_bridge = *v; }
    else if (arg == "--cheats") { auto v = next(); if (!v) return {}; options.cheats = *v; }
    else if (arg == "--texture-pack") { auto v = next(); if (!v) return {}; options.texture_pack = *v; }
    else if (arg == "--texture-pack-list") { auto v = next(); if (!v) return {}; options.texture_pack_list = *v; }
    else if (arg == "--native-only") options.native_only = true;
    else if (arg == "--sdk-manifest") { auto v = next(); if (!v) return {}; options.sdk_manifest = *v; }
    else if (arg == "--emit-sdk-manifest") { auto v = next(); if (!v) return {}; options.emit_sdk_manifest = *v; }
    else if (arg == "--emit-renderer-manifest") { auto v = next(); if (!v) return {}; options.emit_renderer_manifest = *v; }
    else if (arg == "--emit-camera-manifest") { auto v = next(); if (!v) return {}; options.emit_camera_manifest = *v; }
    else if (arg == "--stop-file") { auto v = next(); if (!v) return {}; options.stop_file = *v; }
    else if (arg == "--snapshot-file") { auto v = next(); if (!v) return {}; options.snapshot_file = *v; }
    else if (arg == "--secondary-module") { auto v = next(); if (!v) return {}; options.secondary_modules.emplace_back(*v); }
    else if (arg == "--video-mode") {
      auto v = next(); if (!v) return {}; auto mode = ParseVideoMode(*v); if (!mode) return {};
      options.video_mode = *mode;
    }
    else if (arg == "--dispatch-limit") {
      auto v = next(); if (!v) return {}; auto n = ParseInteger(*v); if (!n) return {};
      options.dispatch_limit = *n;
    }
    else if (arg == "--mem2") options.mem2 = true;
    else if (arg == "--probe-module") options.probe_module = true;
    else if (arg == "--os-hook") {
      auto v = next(); if (!v || !ParseHook(*v, &ParseOsKind, options.os_hooks)) return {};
    }
    else if (arg == "--hle-hook") {
      auto v = next(); if (!v || !ParseHook(*v, &ParseSimpleKind, options.simple_hooks)) return {};
    }
    else if (arg == "-h" || arg == "--help") { Usage(argv[0]); std::exit(0); }
    else return {};
  }
  if (options.native_gx_bridge.empty()) {
    if (const char* bridge = std::getenv("GEKKOAOT_NATIVE_GX_BRIDGE"); bridge && *bridge)
      options.native_gx_bridge = bridge;
  }
  if (options.module.empty() && options.emit_sdk_manifest.empty() && options.emit_camera_manifest.empty() && options.emit_renderer_manifest.empty()) return {};
  if (!options.probe_module && options.dol.empty()) return {};
  return options;
}


// Runtime capture of a linked module the build could not see (v396). Some
// titles assemble their main REL at run time from hidden, obfuscated disc
// data (F-Zero GX: fze.sample.rel builds module 1 and returns its entry).
// When execution reaches such a module, write its linked sections as a
// fixed-address DOL. The next build compiles it as a secondary image (live
// instruction hashes still gate it) and gekkoaotctl relaunches the game.
template <class Memory>
void CaptureLinkedModule(const Memory& memory, std::uint32_t pc) {
  const char* dir = std::getenv("GEKKOAOT_RUNTIME_CAPTURE_DIR");
  if (!dir || !*dir) return;
  auto read = [&](std::uint32_t address, std::uint32_t* out) { return memory.Read32(address, out); };
  std::uint32_t module = 0;
  if (!read(0x800030c8u, &module)) return;
  for (unsigned guard = 0; module && guard < 256; ++guard) {
    std::uint32_t id = 0, next = 0, count = 0, table = 0;
    if (!read(module, &id) || !read(module + 4u, &next) || !read(module + 12u, &count) ||
        !read(module + 16u, &table) || count == 0u || count > 64u)
      return;
    if (table < 0x80000000u) table += module;
    struct Section { std::uint32_t address, size; bool exec; };
    std::vector<Section> sections;
    bool contains = false;
    for (std::uint32_t i = 0; i < count; ++i) {
      std::uint32_t offset = 0, size = 0;
      if (!read(table + i * 8u, &offset) || !read(table + i * 8u + 4u, &size)) return;
      const std::uint32_t address = offset & ~1u;
      if (!address || !size) continue;  // empty or BSS
      if (address < 0x80000000u || std::uint64_t(address) + size > 0x81800000ull) return;
      const bool exec = (offset & 1u) != 0u;
      if (exec && pc >= address && pc < address + size) contains = true;
      sections.push_back({address, size, exec});
    }
    if (contains) {
      std::vector<std::uint8_t> dol(0x100, 0);
      auto put = [&](std::size_t at, std::uint32_t v) {
        dol[at] = std::uint8_t(v >> 24); dol[at + 1] = std::uint8_t(v >> 16);
        dol[at + 2] = std::uint8_t(v >> 8); dol[at + 3] = std::uint8_t(v);
      };
      unsigned text = 0, data = 7;
      std::uint64_t hash = 1469598103934665603ull;
      for (const auto& section : sections) {
        const unsigned index = section.exec ? text++ : data++;
        if ((section.exec && index >= 7u) || (!section.exec && index >= 18u)) return;
        const auto* bytes = memory.Resolve(section.address, section.size);
        if (!bytes) return;
        put(index * 4u, std::uint32_t(dol.size()));
        put(0x48 + index * 4u, section.address);
        put(0x90 + index * 4u, section.size);
        dol.insert(dol.end(), bytes, bytes + section.size);
        while (dol.size() % 32u) dol.push_back(0);
        for (std::uint32_t k = 0; k < section.size; ++k) { hash ^= bytes[k]; hash *= 1099511628211ull; }
      }
      put(0xe0, pc);
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      char name[96];
      std::snprintf(name, sizeof(name), "module-%u-%016llx.dol", id,
                    static_cast<unsigned long long>(hash));
      const auto path = std::filesystem::path(dir) / name;
      if (!std::filesystem::exists(path, ec)) {
        const auto temporary = path.string() + ".tmp";
        std::ofstream(temporary, std::ios::binary)
            .write(reinterpret_cast<const char*>(dol.data()), std::streamsize(dol.size()));
        std::filesystem::rename(temporary, path, ec);
      }
      std::cout << "GEKKOAOT_RUNTIME_MODULE_CAPTURE_V396=1 module=" << id << " pc=0x" << std::hex << pc
                << std::dec << " sections=" << sections.size() << " path=\"" << path.string() << "\"\n";
      return;
    }
    module = next;
  }
}
} // namespace

int main(int argc, char** argv) {
  const auto options = ParseOptions(argc, argv);
  if (!options) { Usage(argv[0]); return 2; }
  PreferPerformanceCores();

  try {
    GekkoAOT::Perf::NativeSamples samples;
    GekkoAOT::Capture::Controller capture;
    GekkoAOT::Native::HostRuntime runtime(options->mem2);
    const char* expected = options->game_id.empty() ? nullptr : options->game_id.c_str();
    if (!options->module.empty()) {
      const auto module_status = runtime.LoadModule(options->module, expected);
      if (module_status != GekkoAOT::Native::ModuleStatus::Ok) {
        std::cerr << "GEKKOAOT_NATIVE_MODULE_ERROR status="
                  << GekkoAOT::Native::ModuleStatusName(module_status)
                  << " detail=\"" << runtime.ModuleLibraryHandle().LastError() << "\"\n";
        return 3;
      }

      const auto* module = runtime.Module();
      // Direct CLI launches need the same per-game shader-cache namespace as
      // launcher launches. Preserve the launcher's explicit game slug.
      if (const char* game=std::getenv("GEKKOAOT_GAME"); !game || !*game) {
#ifdef _WIN32
        _putenv_s("GEKKOAOT_GAME",module->game_id);
#else
        setenv("GEKKOAOT_GAME",module->game_id,1);
#endif
      }
      std::cout << "GEKKOAOT_STANDALONE_HOST_V1=1 game_id=" << module->game_id
                << " entry=0x" << std::hex << module->entry_point << std::dec
                << " cpu_abi=" << module->cpu_abi_version
                << " module_abi=" << module->abi_version << "\n";
    } else {
      std::cout << "GEKKOAOT_SDK_SCAN_HOST_V10=1 module=none mode=dol-static-analysis\n";
    }

    for (const auto& secondary_path : options->secondary_modules) {
      const auto secondary_status = runtime.LoadSecondaryModule(secondary_path, expected);
      if (secondary_status != GekkoAOT::Native::ModuleStatus::Ok) {
        std::cerr << "GEKKOAOT_NATIVE_SECONDARY_MODULE_ERROR status="
                  << GekkoAOT::Native::ModuleStatusName(secondary_status)
                  << " path=\"" << secondary_path.string() << "\" detail=\""
                  << runtime.SecondaryModuleLastError() << "\"\n";
        return 8;
      }
    }
    if (!options->secondary_modules.empty())
      std::cout << "GEKKOAOT_NATIVE_SECONDARY_MODULES=" << runtime.SecondaryModuleCount() << "\n";
    if (options->probe_module) return 0;

    if (!options->boot_bin.empty()) {
      GekkoAOT::Native::GameCubeBootConfig boot_config;
      boot_config.video_mode = options->video_mode;
      const auto boot = runtime.InitializeGameCube(options->boot_bin, boot_config);
      std::cout << "GEKKOAOT_NATIVE_BOOT game_id=" << boot.game_id
                << " video=" << (boot.ntsc ? "ntsc" : "pal")
                << " rtc_ticks=" << boot.rtc_timebase_ticks << "\n";
    }
    if (!options->fst_bin.empty()) {
      const auto fst = runtime.LoadGameCubeFst(options->fst_bin);
      std::cout << "GEKKOAOT_NATIVE_FST address=0x" << std::hex << fst.address
                << " size=0x" << fst.size << std::dec << "\n";
    }
    if (!options->bi2_bin.empty()) {
      const auto bi2 = runtime.LoadGameCubeBi2(options->bi2_bin);
      std::cout << "GEKKOAOT_NATIVE_BI2 address=0x" << std::hex << bi2.address
                << " size=0x" << bi2.size << std::dec << "\n";
    }

    // Per-game mods are opt-in by directory presence. Explicit CLI switches
    // take precedence, then environment, then mods/<GAMEID>/ under cwd.
    const auto game_id = runtime.Module() ? std::string(runtime.Module()->game_id) : std::string{};
    const auto valid_game_id = game_id.size() == 6u &&
        std::all_of(game_id.begin(), game_id.end(), [](unsigned char c) {
          return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        });
    std::filesystem::path mod_root = "mods";
    if (const char* env = std::getenv("GEKKOAOT_MOD_ROOT"); env && *env) mod_root = env;
    if (valid_game_id) mod_root /= game_id;
    const auto choose_path = [&](std::filesystem::path explicit_path, const char* env,
                                 const char* suffix) -> std::filesystem::path {
      if (!explicit_path.empty()) return explicit_path;
      if (const char* setting = std::getenv(env); setting && *setting) return setting;
      if (!valid_game_id) return {};
      auto candidate = mod_root / suffix;
      std::error_code ec;
      return std::filesystem::exists(candidate, ec) ? candidate : std::filesystem::path{};
    };
    const auto cheat_path = choose_path(options->cheats, "GEKKOAOT_CHEATS_FILE", "cheats.txt");
    const auto texture_list = choose_path(options->texture_pack_list, "GEKKOAOT_TEXTURE_PACK_LIST", "texture-packs.txt");
    const auto texture_path = texture_list.empty()
        ? choose_path(options->texture_pack, "GEKKOAOT_TEXTURE_PACK_DIR", "textures")
        : std::filesystem::path{};
    if (!cheat_path.empty()) {
      std::string error;
      if (!runtime.LoadCheats(cheat_path, &error)) {
        std::cerr << "GEKKOAOT_CHEATS_ERROR " << error << "\n";
        return 10;
      }
      std::cout << "GEKKOAOT_CHEATS=1 path=\"" << cheat_path.string() << "\"\n";
    }
    if (!texture_list.empty()) {
      std::error_code ec;
      if (!std::filesystem::is_regular_file(texture_list, ec)) {
        std::cerr << "GEKKOAOT_TEXTURE_PACK_LIST_ERROR path=\"" << texture_list.string() << "\"\n";
        return 11;
      }
#if defined(_WIN32)
      _putenv_s("GEKKOAOT_TEXTURE_PACK_LIST", texture_list.string().c_str());
#else
      setenv("GEKKOAOT_TEXTURE_PACK_LIST", texture_list.string().c_str(), 1);
#endif
    }
    if (!texture_path.empty()) {
      std::error_code ec;
      if (!std::filesystem::is_directory(texture_path, ec)) {
        std::cerr << "GEKKOAOT_TEXTURE_PACK_ERROR path=\"" << texture_path.string() << "\"\n";
        return 11;
      }
#if defined(_WIN32)
      _putenv_s("GEKKOAOT_TEXTURE_PACK_DIR", texture_path.string().c_str());
#else
      setenv("GEKKOAOT_TEXTURE_PACK_DIR", texture_path.string().c_str(), 1);
#endif
    }

    const auto dol = runtime.LoadDolImage(options->dol);
    std::cout << "GEKKOAOT_NATIVE_DOL_LOADED entry=0x" << std::hex << dol.entry_point
              << std::dec << " bytes=" << dol.loaded_bytes << "\n";

    // The normal path consumes the immutable build-time SDK/HLE plan. This is
    // the same plan supplied to DolRecomp for static interception pruning, so
    // compiler and runtime agree exactly on which guest entrypoints are native
    // services. The structural resolver remains the universal bootstrap path
    // used once during compilation and as a compatibility fallback.
    if(options->native_only) runtime.EnableNativeOnly();
    if(runtime.NativeOnly()) std::cerr << "GEKKOAOT_NATIVE_ONLY=1 unsupported=fail coverage=partial documentation=docs/ARCHITECTURE.md\n";
    if (!options->emit_sdk_manifest.empty()) {
      GekkoAOT::Native::AutoRegisterNativeSdk(runtime, options->emit_sdk_manifest);
      return 0;
    }
    if (!options->emit_renderer_manifest.empty()) {
      GekkoAOT::Native::AutoRegisterNativeSdk(runtime,options->emit_renderer_manifest,false,true);
      return 0;
    }
    if (!options->emit_camera_manifest.empty()) {
      GekkoAOT::Native::AutoRegisterNativeSdk(runtime, options->emit_camera_manifest,true);
      return 0;
    }
    if (!options->sdk_manifest.empty()) {
      if (!GekkoAOT::Native::RegisterNativeSdkManifest(runtime, options->sdk_manifest)) {
        std::cerr << "GEKKOAOT_NATIVE_SDK_MANIFEST_ERROR path=\""
                  << options->sdk_manifest.string() << "\"\n";
        return 9;
      }
      GekkoAOT::Native::AutoRegisterNativeSdk(runtime, {}, true);
    } else {
      GekkoAOT::Native::AutoRegisterNativeSdk(runtime);
    }
    for(const auto& secondary:options->secondary_modules) {
      auto cameras=secondary;cameras+=".camera.txt";
      if(std::filesystem::exists(cameras) && !GekkoAOT::Native::RegisterNativeSdkManifest(runtime,cameras)) {
        std::cerr<<"GEKKOAOT_NATIVE_CAMERA_MANIFEST_ERROR path=\""<<cameras.string()<<"\"\n";
        return 9;
      }
    }
    for (const auto& [kind, address] : options->os_hooks) runtime.RegisterOsHook(kind, address);
    for (const auto& [kind, address] : options->simple_hooks) runtime.RegisterSimpleHle(kind, address);

    if (!options->disc_image.empty()) {
      if (!runtime.AttachDiscImage(options->disc_image)) {
        std::cerr << "GEKKOAOT_NATIVE_DI_MEDIA_ERROR path=\""
                  << options->disc_image.string() << "\"\n";
        return 7;
      }
      std::cout << "GEKKOAOT_NATIVE_DI_MEDIA=1 path=\""
                << options->disc_image.string() << "\" backend="
                << runtime.DiscMediaBackend() << " format="
                << runtime.DiscMediaFormat() << "\n";
    }

    if (!options->native_gx_bridge.empty()) {
      if (!runtime.InitializeNativeGX(options->native_gx_bridge)) {
        std::cerr << "GEKKOAOT_NATIVE_GX_ERROR path=\"" << options->native_gx_bridge.string()
                  << "\" detail=\"" << runtime.NativeGXLastError() << "\"\n";
        return 6;
      }
      std::cout << "GEKKOAOT_NATIVE_GX_STANDALONE=1 bridge=\""
                << options->native_gx_bridge.string()
                << "\" fifo=0xCC008000 memory=host-native\n";
    }

    GekkoAOT::Native::RunResult result{};
    bool pgo_stop_observed = false;
    if (options->stop_file.empty() && options->snapshot_file.empty()) {
      result = runtime.Run(options->dispatch_limit);
    } else {
      // PGO needs a normal process exit so compiler-rt writes its counters.
      // Run the AOT runtime in coarse slices only while a stop file is armed;
      // the normal Play path remains one uninterrupted native Run().
      // Explicit diagnostic mode samples guest progress at dispatch
      // boundaries without adding instrumentation to the AOT hot path.
      const bool trace_pc = [] {
        const char* value = std::getenv("GEKKOAOT_NATIVE_PC_TRACE");
        return value && value[0] == '1' && value[1] == '\0';
      }();
      // A dispatch can execute a complete guarded polling region. With the
      // retail AOT quantum, 250K dispatches can take minutes in a GX wait and
      // prevent the controller from stopping or collecting a snapshot.
      // Bound only this explicit diagnostic/control path; normal Run() above
      // still carries no filesystem checks or extra dispatch instrumentation.
      const std::uint64_t stop_poll_dispatches = 4096u;
      std::uint64_t remaining = options->dispatch_limit;
      std::uint64_t total_dispatches = 0;
      std::uint64_t total_cycles = 0;
      while (true) {
        std::error_code stop_ec;
        if (!options->snapshot_file.empty() && std::filesystem::exists(options->snapshot_file, stop_ec)) {
          auto dump_path = options->snapshot_file;
          dump_path += ".mem1.bin";
          std::ofstream dump(dump_path, std::ios::binary | std::ios::trunc);
          const auto bytes = runtime.Memory().Mem1();
          dump.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
          dump.close();
          PrintRuntimeSnapshot(runtime);
          std::cout << "GEKKOAOT_SNAPSHOT_MEMORY path=\"" << dump_path.string()
                    << "\" success=" << unsigned(bool(dump)) << '\n' << std::flush;
          std::filesystem::remove(options->snapshot_file, stop_ec);
        }
        if (!options->stop_file.empty() && std::filesystem::exists(options->stop_file, stop_ec)) {
          // Preserve an acknowledgement for the parent controller.  Merely
          // testing that the request file disappeared after native-run exits is
          // ambiguous because the file is absent before training starts too.
          // Renaming it proves that this process actually observed the GUI Stop.
          auto consumed = options->stop_file;
          consumed += ".consumed";
          std::error_code ack_ec;
          std::filesystem::remove(consumed, ack_ec);
          ack_ec.clear();
          std::filesystem::rename(options->stop_file, consumed, ack_ec);
          if (ack_ec) {
            // Keep shutdown functional even if an unusual filesystem refuses
            // the rename. The parent will then refuse crash salvage rather
            // than misclassifying an unrelated abort as a user Stop.
            std::filesystem::remove(options->stop_file, stop_ec);
          }
          pgo_stop_observed = true;
          result.status = GekkoAOT::Native::RunStatus::HostRequestedExit;
          break;
        }
        std::uint64_t slice = stop_poll_dispatches;
        if (options->dispatch_limit != 0) {
          if (remaining == 0) {
            result.status = GekkoAOT::Native::RunStatus::DispatchLimitReached;
            break;
          }
          slice = std::min(slice, remaining);
        }
        result = runtime.Run(slice);
        total_dispatches += result.dispatches;
        total_cycles += result.cycles;
        if (trace_pc) {
          static unsigned t3_timer_samples = 0;
          if ((runtime.Cpu().pc == 0x802df4acu || runtime.Cpu().pc == 0x803936bcu) &&
              runtime.Cpu().timebase > 0x10000000u &&
              t3_timer_samples++ < 16u)
            std::fprintf(stderr,
                         "GEKKOAOT_T3_TIMER_DIAG pc=%08x f0=%.17g f1=%.17g f2=%.17g f28=%.17g f29=%.17g f30=%.17g f31=%.17g\n",
                         runtime.Cpu().pc, runtime.Cpu().fpr[0], runtime.Cpu().fpr[1],
                         runtime.Cpu().fpr[2], runtime.Cpu().fpr[28], runtime.Cpu().fpr[29],
                         runtime.Cpu().fpr[30], runtime.Cpu().fpr[31]);
          std::uint32_t current_thread = 0;
          std::uint32_t active_head = 0;
          runtime.Memory().Read32(0x800000e4u, &current_thread);
          runtime.Memory().Read32(0x800000dcu, &active_head);
          // Emit one stdio operation so renderer-thread diagnostics cannot
          // splice fields into the middle of the watchdog record.
          std::fprintf(stderr,
                       "GEKKOAOT_NATIVE_PC_TRACE_V106=1 dispatches=%llu pc=%08x "
                       "lr=%08x ctr=%08x cr=%08x msr=%08x downcount=%lld "
                       "tb=%llu vi_halfline=%u ai_samples=%u dsp_ctl=%04x "
                       "pi_cause=%08x pi_mask=%08x current=%08x active_head=%08x "
                       "cp_read=%08x cp_write=%08x cp_distance=%08x "
                       "di_reads=%llu hle_calls=%llu\n",
                       static_cast<unsigned long long>(total_dispatches),
                       runtime.Cpu().pc, runtime.Cpu().lr, runtime.Cpu().ctr,
                       runtime.Cpu().cr, runtime.Cpu().msr,
                       static_cast<long long>(runtime.Cpu().downcount),
                       static_cast<unsigned long long>(runtime.Cpu().timebase),
                       runtime.VideoInterface().HalfLineCount(),
                       runtime.AudioInterface().SampleCounter(),
                       runtime.DspInterface().Control(),
                       runtime.ProcessorInterface().InterruptCauseValue(),
                       runtime.ProcessorInterface().InterruptMaskValue(),
                       current_thread, active_head,
                       runtime.CommandProcessor().FifoReadPointer(),
                       runtime.CommandProcessor().FifoWritePointer(),
                       runtime.CommandProcessor().FifoReadWriteDistance(),
                       static_cast<unsigned long long>(result.di_reads),
                       static_cast<unsigned long long>(result.hle_calls));
        }
        if (options->dispatch_limit != 0) remaining -= std::min(remaining, result.dispatches);
        if (result.status != GekkoAOT::Native::RunStatus::DispatchLimitReached)
          break;
      }
      result.dispatches = total_dispatches;
      result.cycles = total_cycles;
      std::cout << "GEKKOAOT_GRACEFUL_STOP_V20=1 file=\""
                << options->stop_file.string() << "\" dispatches="
                << result.dispatches << " observed=" << (pgo_stop_observed ? 1 : 0)
                << "\n" << std::flush;
    }

    // Stop the asynchronous renderer before emitting the final result and
    // before HostRuntime starts tearing down input/disc/memory in its destructor.
    samples.Finish();
    capture.Finish();
    // An acknowledged Stop must drain GPU work too. Exiting with a live
    // Vulkan queue can leave process reaping blocked in driver cleanup even
    // after the final result was printed. Keep the DSO pinned (HostBridge's
    // existing callback-lifetime rule) and skip only late global destructors.
    // Flush training counters before renderer shutdown while the module lives.
    if (pgo_stop_observed) {
      const int profile_rc = runtime.ModuleLibraryHandle().FlushProfile();
      const int secondary_rc = runtime.FlushSecondaryProfiles();
      std::cout << "GEKKOAOT_PGO_EXPLICIT_FLUSH_V20=1 rc=" << profile_rc
                << " secondary_rc=" << secondary_rc
                << " policy=flush-before-renderer-teardown\n" << std::flush;
      if (profile_rc != 0) return 10;
    }
    if (result.status == GekkoAOT::Native::RunStatus::UncompiledAddress)
      CaptureLinkedModule(runtime.Memory(), result.program_counter);
    // Diagnostic: the guest's main memory as the run ended, for offline analysis.
    if (const char* dump = std::getenv("GEKKOAOT_CRASH_DUMP"); dump && *dump) {
      constexpr std::uint32_t kMem1Bytes = 0x01800000u;
      if (const auto* mem1 = runtime.Memory().Resolve(0x80000000u, kMem1Bytes)) {
        std::ofstream out(dump, std::ios::binary);
        out.write(reinterpret_cast<const char*>(mem1), kMem1Bytes);
        std::cout << "GEKKOAOT_CRASH_DUMP path=\"" << dump << "\" bytes=" << kMem1Bytes << '\n';
      }
    }
    runtime.ShutdownNativeGX();
    GekkoAOT::Perf::Report("runtime");

    std::cout << "GEKKOAOT_NATIVE_RUN_RESULT status=\""
              << GekkoAOT::Native::RunStatusName(result.status) << "\" pc=0x"
              << std::hex << result.program_counter << " fault=0x" << result.fault_address
              << " fault_value=0x" << result.fault_value
              << " lr=0x" << result.link_register
              << " msr=0x" << result.msr
              << " srr0=0x" << result.srr0
              << " srr1=0x" << result.srr1
              << " exception=0x" << result.exception
              << " pi_cause=0x" << result.pi_cause
              << " pi_mask=0x" << result.pi_mask
              << " tb=0x" << result.timebase
              << " di_reads=" << std::dec << result.di_reads
              << " di_bytes=" << result.di_read_bytes
              << " di_failures=" << result.di_read_failures
              << " di_opcode=0x" << std::hex << result.di_last_opcode
              << " di_cmd0=0x" << result.di_command0
              << " di_status=0x" << result.di_status
              << " di_ctl=0x" << result.di_control
              << " di_error=0x" << result.di_last_error
              << " dec=0x" << result.decrementer
              << " dec_pending=" << std::dec << (result.decrementer_pending ? 1 : 0)
              << std::hex << " mmio_last=0x" << result.last_mmio_read
              << std::dec << " mmio_reads=" << result.mmio_reads
              << " mmio_same=" << result.same_mmio_read_streak
              << std::hex << " dsp_ctl=0x" << result.dsp_control
              << " dsp_mail=0x" << result.dsp_mailbox
              << std::dec << " dsp_mail_pending=" << (result.dsp_mail_pending ? 1 : 0)
              << " dsp_bootstrap_loaded=" << (result.dsp_bootstrap_loaded ? 1 : 0)
              << " dsp_bootstrap_running=" << (result.dsp_bootstrap_running ? 1 : 0)
              << " dsp_bootstrap_completed=" << (result.dsp_bootstrap_completed ? 1 : 0)
              << " dsp_task_stage=" << static_cast<unsigned>(result.dsp_task_loader_stage)
              << " dsp_task_pending=" << (result.dsp_task_init_pending ? 1 : 0)
              << " dsp_task_inits=" << result.dsp_task_init_count
              << std::hex << " dsp_cpu_mail=0x" << result.dsp_cpu_mail
              << std::dec << " dsp_cpu_mails=" << result.dsp_cpu_mails
              << " dsp_native=" << (result.dsp_native_core ? 1 : 0)
              << " dsp_rom=" << (result.dsp_rom_loaded ? 1 : 0)
              << std::hex << " dsp_pc=0x" << result.dsp_native_pc
              << " dsp_op=0x" << result.dsp_native_last_opcode
              << std::dec << " dsp_insns=" << result.dsp_native_instructions
              << " dsp_audio_frames=" << result.dsp_audio_frames
              << std::hex << " sp=0x" << result.stack_pointer
              << " halt_w08=0x" << result.halt_stack_word_08
              << " halt_w0c=0x" << result.halt_stack_word_0c
              << " halt_w10=0x" << result.halt_stack_word_10
              << " halt_w94=0x" << result.halt_stack_word_94
              << std::dec << " dispatches=" << result.dispatches
              << " secondary_dispatches=" << result.secondary_dispatches
              << " rel_refreshes=" << result.rel_mapping_refreshes
              << " rel_addr_xlate=" << result.rel_address_translations
              << " rel_addr_miss=" << result.rel_address_misses
              << " idle_waits=" << result.idle_event_waits
              << " idle_wait_cycles=" << result.idle_event_requested_cycles
              << std::hex << " rel_addr_last=0x" << result.rel_last_canonical
              << "->0x" << result.rel_last_runtime
              << std::dec << " hle_calls=" << result.hle_calls << " cycles=" << result.cycles;
    if (!result.halt_text_08.empty())
      std::cout << " halt_text08=\"" << EscapeForLog(result.halt_text_08) << "\"";
    if (!result.halt_text_10.empty())
      std::cout << " halt_text10=\"" << EscapeForLog(result.halt_text_10) << "\"";
    std::cout << "\n";
    {
      const char* label = result.status == GekkoAOT::Native::RunStatus::GuestHalted
          ? "GEKKOAOT_GUEST_HALT_BACKTRACE_V164=1" : "GEKKOAOT_GUEST_FAULT_BACKTRACE_V366=1";
      for (std::uint8_t depth = 0; depth < result.halt_frame_count; ++depth) {
        std::cout << label << " depth="
                  << std::dec << static_cast<unsigned>(depth)
                  << std::hex << " sp=0x" << result.halt_frame_sp[depth]
                  << " caller_lr=0x" << result.halt_frame_caller_lr[depth]
                  << std::dec << "\n";
      }
    }
    // An explicit diagnostic snapshot also captures null-target termination:
    // pc==0 is classified as Completed, but can be an unexpected guest call.
    if (result.status != GekkoAOT::Native::RunStatus::Completed ||
        !options->snapshot_file.empty()) {
      PrintRuntimeSnapshot(runtime);
      if (!options->snapshot_file.empty()) {
        auto dump_path = options->snapshot_file;
        dump_path += ".mem1.bin";
        std::ofstream dump(dump_path, std::ios::binary);
        const auto bytes = runtime.Memory().Mem1();
        dump.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        if (!dump) std::cerr << "[gekkoaot] error: final MEM1 snapshot failed\n";
      }
    }
    // GEKKOAOT_FAULT_MEM1_DUMP=<file> writes MEM1 when the guest stops on
    // a fault (GEKKOAOT_EXIT_MEM1_DUMP on a normal exit), without the sliced
    // run loop that --snapshot-file enables (that changes dispatch timing and
    // can hide timing-dependent failures).
    const bool guest_fault = result.status != GekkoAOT::Native::RunStatus::Completed &&
                             result.status != GekkoAOT::Native::RunStatus::HostRequestedExit;
    const char* fault_dump = std::getenv(guest_fault ? "GEKKOAOT_FAULT_MEM1_DUMP"
                                                     : "GEKKOAOT_EXIT_MEM1_DUMP");
    if (fault_dump && *fault_dump) {
      std::ofstream dump(fault_dump, std::ios::binary);
      const auto bytes = runtime.Memory().Mem1();
      dump.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      std::cout << "GEKKOAOT_FAULT_MEM1_DUMP_V274=" << (dump ? 1 : 0) << " path=\""
                << fault_dump << "\"\n";
    }
    std::cout << std::flush;

    // PGO Stop is a process-lifetime boundary. Counters were flushed before
    // explicit renderer shutdown above; avoid only late global destructors.
    if (pgo_stop_observed) {
      std::cout << "GEKKOAOT_PGO_FAST_EXIT_V20=1 renderer-teardown=drained reason=acknowledged-stop\n"
                << std::flush;
      std::_Exit(0);
    }

    const bool clean_exit =
        result.status == GekkoAOT::Native::RunStatus::Completed ||
        result.status == GekkoAOT::Native::RunStatus::HostRequestedExit;

    const int exit_code = clean_exit ? 0 : 4;

    // NativeGX/Dawn owns asynchronous process-lifetime callbacks.  The
    // renderer was explicitly drained above, but normal C++ process teardown
    // can still run global WebGPU/SDL destructors after the pinned GX DSO has
    // quiesced.  SMB1 reliably reached status=completed and only then died with
    // SIGSEGV (controller code=139).  The same race can also hide a useful guest
    // failure status, as seen after SMB2's OSPanic.  Diagnostics and snapshots
    // are already emitted above, so preserve the intended process exit code and
    // let the OS reclaim the remaining host libraries instead of running the
    // hazardous late global-destructor phase.
    if (!options->native_gx_bridge.empty()) {
      std::cout << "GEKKOAOT_NATIVE_PROCESS_FAST_EXIT_V171=1 exit_code="
                << exit_code
                << " policy=os-reclaim-after-explicit-gx-shutdown\n" << std::flush;
      std::cerr << std::flush;
      std::_Exit(exit_code);
    }

    return exit_code;
  } catch (const std::exception& e) {
    std::cerr << "GEKKOAOT_NATIVE_HOST_ERROR \"" << e.what() << "\"\n";
    return 5;
  }
}
