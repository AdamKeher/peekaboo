// peekaboo-headless — the emulator and the MCP tool server with no window.
//
// For an agent that starts Peekaboo as a child process, drives it through the MCP tools
// (GET /tools, POST /tool: core/McpServer.h) and stops it: no GLFW, no OpenGL, no Dear ImGui, no
// file dialogs, no sound device. It links adm_core alone and builds with ADM_BUILD_GUI off.
//
// What the application spreads over Application, EmulatorView and the debugger windows is here
// a machine (core::Machine, and what HeadlessHost adds to it), a console (HeadlessConsole) and
// the loop at the bottom of this file, which is the application's frame without the drawing:
// drain the tool requests, advance the machine.
//
// The run control and the breakpoints - PC, conditional, watchpoints with their log, exception,
// beam, disk, Copper, KPrintF and DOS breakpoints - are the application's own code
// (core/MachineRunControl.h, core/BreakpointModel.h), not copies of it. A tool backed by one of
// the application's other windows has no hook here and answers that it is unavailable: the
// profiler, the blitter / register / disk logs, frame history, debug symbols, the
// disk-filesystem tools and everything about Peekaboo's own UI.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include "HeadlessConsole.h"
#include "HeadlessHost.h"
#include "core/AddressDescriber.h"
#include "core/AmigaEmulator.h"
#include "core/ApngWriter.h"
#include "core/ArMemoryAccess.h"
#include "core/CheckpointProfile.h"
#include "core/CompiledProgram.h"
#include "core/Constants.h"
#include "core/CpuTraceHistory.h"
#include "core/EmulatorMemoryAccess.h"
#include "core/EmulatorStateOps.h"
#include "core/EmulatorStateStore.h"
#include "core/ExocetPack.h"
#include "core/ExocetSession.h"
#include "core/FrameTimeline.h"
#include "core/GifRecorder.h"
#include "core/GuestDebugService.h"
#include "core/HexUtil.h"
#include "core/LaunchOptions.h"
#include "core/LibraryCallTracer.h"
#include "core/Logger.h"
#include "core/MachineLogs.h"
#include "core/McpServer.h"
#include "core/McpToolHandler.h"
#include "core/McpWaveformTools.h"
#include "core/MemoryAnnotations.h"
#include "core/MemorySnapshotStore.h"
#include "core/MountedDisk.h"
#include "core/PathUtf8.h"
#include "core/PaulaState.h"
#include "core/PaulaStems.h"
#include "core/PictureCompare.h"
#include "core/PrivateFeatures.h"
#include "core/ProgramDebugHooks.h"
#include "core/ProgramSymbols.h"
#include "core/ReverseSession.h"
#include "core/RipToolsService.h"
#include "core/SourceDebugEngine.h"
#include "core/TraceProfile.h"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

using adm::headless::HeadlessConsole;
using adm::headless::HeadlessHost;
using nlohmann::json;

// Set by SIGINT / SIGTERM and by the shutdown tool; the main loop ends on it.
volatile std::sig_atomic_t g_quit = 0;

void OnSignal(int) { g_quit = 1; }

void Usage()
{
    fmt::print(
        "Usage: peekaboo-headless --mcp-token T [options] [disk image]\n"
        "       peekaboo-headless --frames N [picture options] [options] [disk image]\n\n"
        "Runs the emulator and the MCP tool server with no window. The disk image, if given,\n"
        "is the document the 'start' tool boots from DF0.\n\n"
        "With --frames (or --seconds) and no --mcp-token it is a batch run instead: boot, run\n"
        "that many frames at full speed, write or check the picture, print one line of JSON\n"
        "to stdout and exit - 0 done (and matched), 3 the picture did not match, 1 failed,\n"
        "2 a bad command line.\n\n"
        "Batch options:\n"
        "  --frames N        Frames to run from power-on.\n"
        "  --seconds S       The same in seconds of PAL time (S x 50 frames).\n"
        "  --screenshot F    Write the last frame as a PNG.\n"
        "  --expect F        Compare the last frame with F: a PNG, or raw 8-bit RGB (vAmiga's\n"
        "                    716x285 regression pictures are recognised by their size).\n"
        "  --raw-size WxH    The size of a raw --expect file of another size.\n"
        "  --search N|XxY    Let the reference sit up to N (or X, Y) pixels off the capture.\n"
        "  --offset XxY      Centre that search on this offset: the reference's top left is the\n"
        "                    capture's (X, Y). vAmiga's pictures against an A500's: -22x0.\n"
        "  --region X,Y,W,H  Compare only this rectangle of the reference.\n"
        "  --channel-tolerance N  A colour channel this close counts as equal (default 0).\n"
        "  --tolerance P     Percent of the compared pixels allowed to differ (default 0).\n"
        "  --coverage P      Percent of the reference the capture must cover (default 90);\n"
        "                    reference pixels past the capture's edge are not compared.\n"
        "  --diff F          Write a PNG of the reference with the differing pixels red.\n"
        "  --dump-frames DIR Write every frame (or every --dump-every K) as "
        "DIR/frame_NNNNNN.png.\n"
        "  --black-palette   Power on with all 32 colour registers black, as vAmiga does.\n"
        "                    PuAE fills them with random values, like WinUAE (Denise powers\n"
        "                    up undefined), so a test that shows a colour it never set\n"
        "                    would otherwise draw it in whatever the fill left there.\n"
        "  --gif F           Write the run as an animated GIF (256 colours a frame).\n"
        "  --apng F          Write the run as an animated PNG (lossless).\n"
        "  --clip-every K    A clip frame every K frames (default 2: 25 a second on PAL).\n"
        "  --clip-from N     The first clip frame (default K).\n"
        "  --audio F         Write what the core played as a stereo WAV.\n"
        "  --stems PREFIX    Write each of Paula's four voices as PREFIX_ch0.wav .. _ch3.wav:\n"
        "                    mono, before the mix, the filter and the channel mask.\n"
        "  --benchmark       Report how fast the run went: frames a second, times real time,\n"
        "                    and the time a frame took (average, median, 95th, 99th, worst),\n"
        "                    as the JSON's \"benchmark\" object, with the core's version.\n"
        "                    peekaboo_perf_gate holds it against a baseline (tests/perf/).\n"
        "  --waveform F      Write the chip bus colour clock by colour clock as a VCD for\n"
        "                    GTKWave (WAVE in the console): the run's last frame, or:\n"
        "  --waveform-frames K  Frames to write (default 1, at most 500).\n"
        "  --waveform-clocks N  Colour clocks to write instead (or as well: the first bound).\n"
        "  --waveform-from N  Look for the start from frame N on instead of the last K frames\n"
        "                    (the first frame the DMA record covers whole).\n"
        "  --waveform-pc A   Start at the first instruction at address A (hex) at or after\n"
        "                    --waveform-from (default: from power-on).\n"
        "  --waveform-beam V[,H]  Start at scanline V, colour clock H (decimal).\n\n"
        "Options:\n"
        "  --mcp-port N      MCP tool server port on 127.0.0.1. 0, the default, takes a free\n"
        "                    one.\n"
        "  --mcp-token T     MCP token, sent by clients as X-Peekaboo-Token. Required.\n"
        "  --profile DIR     Keep the memory annotations and saved states in DIR (created if\n"
        "                    missing) instead of next to the exe.\n"
        "  --model ID        Select a machine preset (e.g. A500) before running.\n"
        "  --core PATH       Load this emulator core instead of the bundled core.\n"
        "  --turbo           Run flat out instead of at the machine's own speed.\n"
        "  --rtc T           Fix the battery-backed clock at T - seconds since 1970, or\n"
        "                    YYYY-MM-DD[THH:MM[:SS]] - moving on with emulated time from\n"
        "                    power-on, so every run reads the same date (batch runs too).\n"
        "  --run             Start the machine at once.\n"
        "  -h, --help        Show this help message.\n\n"
        "Once the server is up, one line is printed to stdout:\n"
        "  peekaboo-headless: MCP listening on 127.0.0.1:<port>\n"
        "Everything else - the log - goes to stderr. SIGINT, SIGTERM and the 'shutdown' tool\n"
        "end the process with status 0.\n");
}

// Sends everything written to stdout from here on to stderr and returns a stream on the real
// stdout. The log (core/Logger.h) and the core both print to stdout, and the parent process
// reads one line there: where to connect.
FILE* TakeStdout()
{
    std::fflush(stdout);
#ifdef _WIN32
    const int saved = _dup(_fileno(stdout));
    if (saved < 0 || _dup2(_fileno(stderr), _fileno(stdout)) != 0)
        return stdout;
    FILE* out = _fdopen(saved, "w");
#else
    const int saved = dup(STDOUT_FILENO);
    if (saved < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
        return stdout;
    FILE* out = fdopen(saved, "w");
#endif
    // The log is read as it happens, and stdout is block-buffered when it is not a terminal.
    std::setvbuf(stdout, nullptr, _IOLBF, BUFSIZ);
    return out ? out : stdout;
}

struct Options
{
    bool turbo = false;
    bool run = false;
    std::string document;

    // Batch run: no MCP server; run, write or check the picture, exit.
    uint64_t frames = 0;
    std::string screenshot;
    std::string expect;
    std::string diff;
    std::string dumpDir;
    uint64_t dumpEvery = 1;
    int rawWidth = 0;
    int rawHeight = 0;
    int searchX = 0;
    int searchY = 0;
    int offsetX = 0;
    int offsetY = 0;
    int region[4] = {0, 0, 0, 0}; // x, y, w, h; w 0 = all
    int channelTolerance = 0;
    double tolerancePercent = 0.0;
    double coveragePercent = 90.0;
    bool blackPalette = false;
    std::string gif;
    std::string apng;
    uint64_t clipEvery = 2;
    uint64_t clipFrom = 0; // 0: clipEvery
    std::string audio;
    std::string stems;
    bool benchmark = false;
    std::string waveform;
    uint64_t waveformFrames = 0; // 0: 1, or no frame bound with --waveform-clocks
    uint64_t waveformClocks = 0;
    uint64_t waveformFrom = 0; // 0: the last waveformFrames frames (Now), power-on (PC, beam)
    adm::core::WaveTrigger waveformTrigger = adm::core::WaveTrigger::Now;
    uint32_t waveformPc = 0;
    int waveformLine = 0;
    int waveformHpos = 0;

    int64_t rtc = 0; // fixed clock, seconds since 1970; 0 = the host's

    bool Batch() const
    {
        return frames > 0 || !screenshot.empty() || !expect.empty() || !dumpDir.empty() ||
               !gif.empty() || !apng.empty() || !audio.empty() || !stems.empty() || benchmark ||
               !waveform.empty();
    }
};

// "WxH" or a single number for both. Negative numbers only when `signedOk`.
bool ParsePair(const std::string& text, int& a, int& b, bool signedOk = false)
{
    char* end = nullptr;
    const long x = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || (x < 0 && !signedOk))
        return false;
    if (*end == '\0') {
        a = b = static_cast<int>(x);
        return true;
    }
    if (*end != 'x' && *end != 'X')
        return false;
    const char* rest = end + 1;
    const long y = std::strtol(rest, &end, 10);
    if (end == rest || *end != '\0' || (y < 0 && !signedOk))
        return false;
    a = static_cast<int>(x);
    b = static_cast<int>(y);
    return true;
}

// A path from the command line, which is read as UTF-8. Windows hands main() its command line in
// the ANSI code page, where a path outside ASCII is not UTF-8: refused here with a message, not
// thrown on (EMU-10).
std::optional<std::filesystem::path> ArgumentPath(const std::string& what, const std::string& text)
{
    auto path = adm::core::PathFromUtf8(text);
    if (!path)
        fmt::print(stderr,
                   "peekaboo-headless: {} '{}' is not UTF-8 text; name it in ASCII characters "
                   "(an 8.3 short name will do)\n",
                   what, text);
    return path;
}

bool ParseCount(const char* text, uint64_t& out)
{
    char* end = nullptr;
    const unsigned long long v = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0')
        return false;
    out = v;
    return true;
}

// The application's own launch options where they mean the same thing (core/LaunchOptions.h),
// so the profile directory reaches the stores that read it. False on a bad command line.
bool ParseOptions(int argc, char** argv, Options& options)
{
    auto& launch = adm::core::GetLaunchOptions();
    launch.mcpPort = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == "--profile" && hasValue) {
            const auto dir = ArgumentPath(arg, argv[++i]);
            if (!dir)
                return false;
            launch.profileDir = std::filesystem::absolute(*dir);
        } else if (arg == "--mcp-port" && hasValue) {
            char* end = nullptr;
            const long port = std::strtol(argv[++i], &end, 10);
            if (*end != '\0' || port < 0 || port > 65535) {
                fmt::print(stderr, "peekaboo-headless: bad --mcp-port '{}'\n", argv[i]);
                return false;
            }
            launch.mcpPort = static_cast<int>(port);
        } else if (arg == "--mcp-token" && hasValue) {
            launch.mcpToken = argv[++i];
        } else if (arg == "--model" && hasValue) {
            launch.model = argv[++i];
        } else if (arg == "--core" && hasValue) {
            const auto corePath = ArgumentPath(arg, argv[++i]);
            if (!corePath)
                return false;
            adm::AmigaEmulator::SetDefaultCorePath(
                adm::core::PathToUtf8(std::filesystem::absolute(*corePath)));
        } else if (arg == "--turbo") {
            options.turbo = true;
        } else if (arg == "--run") {
            options.run = true;
        } else if ((arg == "--frames" || arg == "--seconds") && hasValue) {
            uint64_t n = 0;
            if (!ParseCount(argv[++i], n) || n == 0) {
                fmt::print(stderr, "peekaboo-headless: bad {} '{}'\n", arg, argv[i]);
                return false;
            }
            options.frames = arg == "--seconds" ? n * 50 : n;
        } else if (arg == "--screenshot" && hasValue) {
            options.screenshot = argv[++i];
        } else if (arg == "--expect" && hasValue) {
            options.expect = argv[++i];
        } else if (arg == "--diff" && hasValue) {
            options.diff = argv[++i];
        } else if (arg == "--dump-frames" && hasValue) {
            options.dumpDir = argv[++i];
        } else if (arg == "--dump-every" && hasValue) {
            if (!ParseCount(argv[++i], options.dumpEvery) || options.dumpEvery == 0) {
                fmt::print(stderr, "peekaboo-headless: bad --dump-every '{}'\n", argv[i]);
                return false;
            }
        } else if (arg == "--region" && hasValue) {
            int* r = options.region;
            if (std::sscanf(argv[++i], "%d,%d,%d,%d", &r[0], &r[1], &r[2], &r[3]) != 4 ||
                r[2] <= 0 || r[3] <= 0) {
                fmt::print(stderr, "peekaboo-headless: bad --region '{}' (X,Y,W,H)\n", argv[i]);
                return false;
            }
        } else if (arg == "--offset" && hasValue) {
            if (!ParsePair(argv[++i], options.offsetX, options.offsetY, /*signedOk=*/true)) {
                fmt::print(stderr, "peekaboo-headless: bad --offset '{}'\n", argv[i]);
                return false;
            }
        } else if ((arg == "--raw-size" || arg == "--search") && hasValue) {
            int a = 0, b = 0;
            if (!ParsePair(argv[++i], a, b)) {
                fmt::print(stderr, "peekaboo-headless: bad {} '{}'\n", arg, argv[i]);
                return false;
            }
            if (arg == "--raw-size") {
                options.rawWidth = a;
                options.rawHeight = b;
            } else {
                options.searchX = a;
                options.searchY = b;
            }
        } else if (arg == "--channel-tolerance" && hasValue) {
            options.channelTolerance = std::atoi(argv[++i]);
        } else if (arg == "--tolerance" && hasValue) {
            options.tolerancePercent = std::atof(argv[++i]);
        } else if (arg == "--coverage" && hasValue) {
            options.coveragePercent = std::atof(argv[++i]);
        } else if (arg == "--black-palette") {
            options.blackPalette = true;
        } else if (arg == "--gif" && hasValue) {
            options.gif = argv[++i];
        } else if (arg == "--apng" && hasValue) {
            options.apng = argv[++i];
        } else if ((arg == "--clip-every" || arg == "--clip-from") && hasValue) {
            uint64_t n = 0;
            if (!ParseCount(argv[++i], n) || n == 0) {
                fmt::print(stderr, "peekaboo-headless: bad {} '{}'\n", arg, argv[i]);
                return false;
            }
            (arg == "--clip-every" ? options.clipEvery : options.clipFrom) = n;
        } else if (arg == "--audio" && hasValue) {
            options.audio = argv[++i];
        } else if (arg == "--stems" && hasValue) {
            options.stems = argv[++i];
        } else if (arg == "--benchmark") {
            options.benchmark = true;
        } else if (arg == "--waveform" && hasValue) {
            options.waveform = argv[++i];
        } else if ((arg == "--waveform-frames" || arg == "--waveform-clocks" ||
                    arg == "--waveform-from") &&
                   hasValue) {
            uint64_t n = 0;
            if (!ParseCount(argv[++i], n) || n == 0) {
                fmt::print(stderr, "peekaboo-headless: bad {} '{}'\n", arg, argv[i]);
                return false;
            }
            (arg == "--waveform-frames"   ? options.waveformFrames
             : arg == "--waveform-clocks" ? options.waveformClocks
                                          : options.waveformFrom) = n;
        } else if (arg == "--waveform-pc" && hasValue) {
            const auto pc = adm::core::ParseHexAddress(argv[++i]);
            if (!pc) {
                fmt::print(stderr, "peekaboo-headless: bad --waveform-pc '{}' (hex)\n", argv[i]);
                return false;
            }
            options.waveformTrigger = adm::core::WaveTrigger::Pc;
            options.waveformPc = *pc;
        } else if (arg == "--waveform-beam" && hasValue) {
            int v = 0, h = 0;
            const int n = std::sscanf(argv[++i], "%d,%d", &v, &h);
            if (n < 1 || v < 0 || h < 0) {
                fmt::print(stderr, "peekaboo-headless: bad --waveform-beam '{}' (V[,H])\n",
                           argv[i]);
                return false;
            }
            options.waveformTrigger = adm::core::WaveTrigger::Beam;
            options.waveformLine = v;
            options.waveformHpos = n == 2 ? h : 0;
        } else if (arg == "--rtc" && hasValue) {
            if (!adm::core::ParseClockTime(argv[++i], options.rtc)) {
                fmt::print(stderr,
                           "peekaboo-headless: bad --rtc '{}' (seconds since 1970, or "
                           "YYYY-MM-DD[THH:MM[:SS]])\n",
                           argv[i]);
                return false;
            }
        } else if (!arg.empty() && arg[0] != '-' && options.document.empty()) {
            options.document = arg;
        } else {
            fmt::print(stderr, "peekaboo-headless: unknown or incomplete option '{}'\n", arg);
            return false;
        }
    }
    if (options.Batch()) {
        if (launch.mcpToken) {
            fmt::print(stderr, "peekaboo-headless: a batch run has no MCP server - leave out "
                               "--mcp-token, or the batch options\n");
            return false;
        }
        if (options.frames == 0) {
            fmt::print(stderr, "peekaboo-headless: a batch run needs --frames or --seconds\n");
            return false;
        }
        if (!options.diff.empty() && options.expect.empty()) {
            fmt::print(stderr, "peekaboo-headless: --diff needs --expect\n");
            return false;
        }
        if (options.waveform.empty() &&
            (options.waveformFrames || options.waveformClocks || options.waveformFrom ||
             options.waveformTrigger != adm::core::WaveTrigger::Now)) {
            fmt::print(stderr, "peekaboo-headless: the --waveform-* options need --waveform\n");
            return false;
        }
        return true;
    }
    if (!launch.mcpToken || launch.mcpToken->empty()) {
        // The server refuses every request without a token (it fails closed).
        fmt::print(stderr, "peekaboo-headless: --mcp-token is required\n");
        return false;
    }
    return true;
}

// The stores Application owns and hands to the MCP tools, for the ones that need nothing else.
struct Stores
{
    explicit Stores(adm::core::Machine* machine)
        : logs([machine]() -> adm::AmigaEmulator* { return &machine->Emulator(); })
    {
    }

    adm::core::MemoryAnnotations annotations;
    adm::core::MemorySnapshotStore memorySnapshots;
    adm::core::CpuTraceHistory cpuTraceHistory;
    adm::core::LibraryCallTracer libraryTracer;
    // The blitter, register-write and disk logs, harvested after every core run.
    adm::core::MachineLogs logs;
    // Frame history: recorded from the emulator's frame-complete hook once an agent asks for it
    // (get_frame_history record:true), as in the application with no debugger window open.
    adm::core::FrameTimeline timeline;
    // Reverse execution over that history, as the application's DebugSession.
    adm::core::ReverseSession reverse;
    // ENGINE9000's guest debug registers, and the checkpoints and frame timing they feed - the
    // application keeps the profile and the log in its Checkpoints window.
    adm::core::CheckpointProfile checkpoints;
    adm::core::FrameTimingLog frameTiming;
    adm::core::GuestDebugService guestDebug;
    // The program's debug info - the document's sibling .elf, or what attach_symbols and
    // load_binary placed - as the application's CompiledProgram holds it (no HTTP server).
    adm::core::CompiledProgram program;
    // The source debug context built from it, rebuilt after every run so the seglist walk
    // follows the program's load base (Application::PushSourceDebugContext).
    adm::core::SourceDebugContext sourceContext;
    adm::core::ActiveDebugInfo pushedDebugInfo;
    uint64_t pushedProgramEpoch = 0;
    uint64_t sourceEpoch = 0;
    bool sourceContextPushed = false;
    std::vector<adm::core::ProgramSymbol> programSymbols;
    // step/next/finish, print, locals and source locations, as the application's.
    adm::core::SourceDebugEngine sourceDebug;
    // get_profile over the last traced run (set_cpu_trace turns the trace on).
    adm::core::TraceProfile profile;
    // The Exocet sync pack found beside the document, and the session the Exocet tools drive
    // (private builds, as in the application). Nothing here can trust a kit, so a pack's kit
    // commands never run: the Exocet window is where a kit is trusted.
    adm::core::ExocetSession exocet;
    std::shared_ptr<adm::core::ExocetPack> exocetPack;
    std::string exocetError;
    // The loaded floppy's filesystem, for the disk tools and DIR / XFD / RIP, and xfd-native and
    // prowiz (found beside the executable, as the application looks for them by default).
    adm::core::MountedDisk disk;
    adm::core::RipToolsService ripTools;
};

bool SameDebugReaders(const adm::core::ActiveDebugInfo& a, const adm::core::ActiveDebugInfo& b)
{
    return a.symbols == b.symbols && a.lines == b.lines && a.inlines == b.inlines &&
           a.frames == b.frames && a.variables == b.variables;
}

// Application::PushSourceDebugContext: the readers in force, and where the program sits now.
void PushSourceContext(adm::core::Machine* machine, Stores* stores)
{
    const adm::core::ActiveDebugInfo info = stores->program.Resolve({});
    const uint64_t programEpoch = stores->program.DebugInfoEpoch();
    if (!stores->sourceContextPushed || !SameDebugReaders(info, stores->pushedDebugInfo) ||
        programEpoch != stores->pushedProgramEpoch)
        ++stores->sourceEpoch;
    stores->sourceContextPushed = true;
    stores->pushedDebugInfo = info;
    stores->pushedProgramEpoch = programEpoch;
    stores->sourceContext = adm::core::BuildSourceDebugContext(
        info, stores->program, machine->IsRunning() ? &machine->Emulator() : nullptr);
    stores->sourceContext.epoch = stores->sourceEpoch;
    stores->programSymbols = adm::core::CollectProgramSymbols(&stores->sourceContext, nullptr,
                                                              &stores->annotations.All());
}

// Application::SyncSourceDebugContext: rebuilt only when the readers changed.
void SyncSourceContext(adm::core::Machine* machine, Stores* stores)
{
    if (stores->sourceContextPushed &&
        SameDebugReaders(stores->program.Resolve({}), stores->pushedDebugInfo) &&
        stores->program.DebugInfoEpoch() == stores->pushedProgramEpoch)
        return;
    PushSourceContext(machine, stores);
}

// A document took the machine, and everything the application keys to its active document
// follows: its sibling .elf (or the executable's own hunk debug info) is the program's debug info,
// its Exocet pack the session's, and a disk image's filesystem what the disk tools read.
void OnDocumentLoaded(HeadlessHost* headless, Stores* stores, const std::string& path)
{
    stores->program.LoadDebugInfo(path);
    PushSourceContext(&headless->Machine(), stores);

    // A disk image's filesystem, for the disk tools; anything else (an executable, a CD) has none.
    if (!stores->disk.Mount(headless->DocumentPath(), headless->DocumentData(),
                            headless->DocumentExtension()))
        stores->disk.Unmount();

    // The Exocet sync pack, found by the same rules as the .elf. Only JSON is read here.
    stores->exocetPack.reset();
    stores->exocetError.clear();
    if (auto exocetPath = adm::core::PrivateFeatures() ? adm::core::ExocetPack::FindSibling(path)
                                                       : std::nullopt) {
        auto pack = std::make_shared<adm::core::ExocetPack>();
        std::string error;
        if (pack->Load(*exocetPath, &error)) {
            adm::core::Logger::Info("Exocet: loaded {} tracks, {} keys from {}",
                                    pack->Tracks().size(), pack->KeyCount(), *exocetPath);
            stores->exocetPack = std::move(pack);
        } else {
            adm::core::Logger::Warn("Exocet: {}", error);
            stores->exocetError = error;
        }
    }
    stores->exocet.SetPack(stores->exocetPack, stores->exocetError, path);
}

// A UAE state file (.uss): a machine to restore rather than a document.
bool IsUssPath(const std::string& path)
{
    const auto file = adm::core::PathFromUtf8(path);
    if (!file)
        return false;
    std::string ext = adm::core::PathToUtf8(file->extension());
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return ext == ".uss";
}

// A .uss restored into the running machine, as the application's import_state does.
bool ImportHeadlessUss(HeadlessHost* headless, const std::string& path, std::string& error)
{
    const auto file = adm::core::PathFromUtf8(path);
    if (!file) {
        error = "the path is not UTF-8 text";
        return false;
    }
    adm::core::Machine& machine = headless->Machine();
    if (!machine.IsRunning())
        headless->Start();
    const auto r = machine.ImportUssState(*file, adm::core::UssSnapshotName(*file));
    for (const auto& note : r.notes)
        adm::core::Logger::Info("State import: {}", note);
    if (!r.ok)
        error = r.error;
    return r.ok;
}

// The one way a document is loaded here, by the load_document tool, the console's LOAD and the
// command line alike: a UAE state file is a machine to restore, as in the application
// (import_state); anything else becomes the document, and what is keyed to the document follows
// it (OnDocumentLoaded).
bool LoadHeadlessDocument(HeadlessHost* headless, Stores* stores, const std::string& path,
                          std::string& error)
{
    if (!adm::core::PathFromUtf8(path)) {
        error = "the path is not UTF-8 text";
        return false;
    }
    if (IsUssPath(path))
        return ImportHeadlessUss(headless, path, error);
    if (!headless->LoadDocument(path, error))
        return false;
    OnDocumentLoaded(headless, stores, path);
    return true;
}

// Application::SetupExocet for a machine with no windows: the machine-facing hooks; no player
// to listen in, and no store to trust a kit in.
void WireExocet(HeadlessHost* headless, Stores* stores)
{
    adm::core::Machine* machine = &headless->Machine();
    namespace fs = std::filesystem;
    adm::core::ExocetSession::Hooks hooks;
    hooks.block = [machine]() -> const adm::core::ExocetBlockState* {
        auto* emu = &machine->Emulator();
        return emu && machine->IsRunning() ? &emu->GetExocetBlock() : nullptr;
    };
    hooks.memory = [machine]() -> const adm::core::ExocetMemoryState* {
        auto* emu = &machine->Emulator();
        return emu && machine->IsRunning() ? &emu->GetExocetMemory() : nullptr;
    };
    hooks.paused = [machine]() { return machine->IsPaused(); };
    // RAM only - chip, slow, fast: the arena and the block are never anywhere else
    hooks.writeRam = [machine](uint32_t addr, const uint8_t* data, size_t size) {
        auto* emu = &machine->Emulator();
        if (!emu)
            return false;
        adm::core::ArMemoryAccess mem;
        std::vector<adm::core::ArMemoryAccess::Region> regions;
        for (const auto& r : emu->GetMemoryRegions())
            if (r.hostPtr && r.writable)
                regions.push_back({r.hostPtr, r.amigaAddr, r.size, r.name, r.writable});
        mem.SetRegions(std::move(regions));
        std::string error;
        return mem.Write(addr, data, size, error);
    };
    hooks.releaseTimeline = [stores]() { stores->timeline.ReleaseMachine(); };
    hooks.clearTimeline = [stores]() { stores->timeline.Clear(); };
    hooks.stateChanged = [machine]() { machine->Breakpoints().MarkNeedsRefresh(); };
    // Write ADF over the pack's disk: the machine stopped first (it holds the disk), the old one
    // kept beside it, the document reloaded so what is loaded is what is on the disk.
    hooks.replaceDisk = [headless, machine, stores](const std::string& path,
                                                    const std::vector<uint8_t>& disk,
                                                    std::string& error) {
        const fs::path target = fs::u8path(path);
        if (machine->IsRunning())
            machine->Stop();
        std::error_code ec;
        if (fs::exists(target, ec)) {
            fs::copy_file(target, fs::path(target.string() + ".bak"),
                          fs::copy_options::overwrite_existing, ec);
            if (ec) {
                error = "could not keep the old disk as .bak: " + ec.message();
                return false;
            }
        }
        const fs::path tmp = fs::path(target.string() + ".tmp");
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(disk.data()),
                      static_cast<std::streamsize>(disk.size()));
            out.close(); // the last of the disk is written here (EMU-14)
            if (!out) {
                error = "could not write " + tmp.string();
                return false;
            }
        }
        fs::rename(tmp, target, ec);
        if (ec) {
            error = "could not replace " + path + ": " + ec.message();
            return false;
        }
        if (!headless->LoadDocument(path, error))
            return false;
        OnDocumentLoaded(headless, stores, path);
        return true;
    };
    hooks.bootDisk = [headless]() {
        if (headless->HasDocument())
            headless->Start();
    };
    hooks.paula = [machine]() {
        auto* emu = &machine->Emulator();
        return emu && emu->IsGameLoaded()
                   ? adm::core::BuildPaulaState(*emu, emu->IsMuted(), emu->GetAudioChannelMask())
                   : adm::core::PaulaStateSnapshot{};
    };
    hooks.breakAt = [machine, stores](int framesAhead) {
        // a frame replayed out of the history is not the demo reaching the row
        auto* emu = &machine->Emulator();
        if (!emu || stores->timeline.IsReplayInProgress())
            return;
        if (framesAhead <= 0)
            emu->RequestHostBreak();
        else
            emu->SetFrameBreakTarget(emu->GetTotalFrameCount() + framesAhead);
    };
    hooks.listen = [](const std::vector<uint8_t>&, const std::string& title) {
        adm::core::Logger::Info("Exocet: no player here to listen to {} in", title);
    };
    stores->exocet.SetHooks(std::move(hooks));
    stores->exocet.SetTrustStore([](const std::string&) { return false; },
                                 [](const std::string&) {});
    // What ships beside the executable, else the Python on PATH and no tools directory.
    std::error_code ec;
    const fs::path here = fs::current_path(ec);
#ifdef _WIN32
    const fs::path py = here / "python" / "python.exe";
#else
    const fs::path py = here / "python" / "bin" / "python3";
#endif
    const std::string python = fs::is_regular_file(py, ec) ? py.string() : std::string("python");
    const std::string tools =
        fs::is_directory(here / "exocet-tools", ec) ? (here / "exocet-tools").string() : "";
    stores->exocet.SetTools({python, tools});
}

// The source-level debugger, as the application wires it. What comes back keeps the step's
// break filter on the machine; a stop the machine's own filter swallowed reaches the step
// through MachineEvents::OnBreakSwallowed.
[[nodiscard]] adm::core::Subscription WireSourceDebug(adm::core::Machine* machine, Stores* stores)
{
    adm::core::CompiledProgram::Ops ops;
    ops.emulator = [machine]() -> adm::AmigaEmulator* { return &machine->Emulator(); };
    ops.isRunning = [machine]() { return machine->IsRunning(); };
    ops.isPaused = [machine]() { return machine->IsPaused(); };
    stores->program.Init(std::move(ops), nullptr);

    adm::core::SourceDebugEngine::Deps d;
    d.emulator = [machine]() -> adm::AmigaEmulator* { return &machine->Emulator(); };
    d.run = &machine->Run();
    d.breakpoints = &machine->Breakpoints();
    d.syncContext = [machine, stores]() { SyncSourceContext(machine, stores); };
    d.context = [stores]() -> const adm::core::SourceDebugContext& {
        return stores->sourceContext;
    };
    d.programSymbols = [stores]() -> const std::vector<adm::core::ProgramSymbol>& {
        return stores->programSymbols;
    };
    // No windows: the step's end goes to the log, and the MCP step tool reads lastStep.
    d.onStepEnded = [](const adm::core::SourceStepReport& report, bool, bool) {
        adm::core::Logger::Info("Debugger: {}", report.text);
    };
    stores->sourceDebug.Init(std::move(d));
    // A source step running over a call or to a return: its own stops are swallowed.
    return machine->AddBreakFilter(adm::core::Machine::BreakStage::AfterBuiltin,
                                   [stores]() { return stores->sourceDebug.FilterBreak(); });
}

// Application::WireFrameTimeline for a machine with no windows: the transport is the run
// control's, no debugger window is ever open, and the MCP server is what this program is.
void WireFrameTimeline(adm::core::Machine* machine, adm::core::FrameTimeline* timeline)
{
    adm::core::FrameTimelineOps ops;
    ops.emulator = [machine]() -> adm::AmigaEmulator* { return &machine->Emulator(); };
    ops.isRunning = [machine]() { return machine->IsRunning(); };
    ops.isPaused = [machine]() { return machine->IsPaused(); };
    ops.setPaused = [machine](bool paused) { machine->Run().SetPaused(paused); };
    ops.stepFrame = [machine]() { machine->Run().StepFrame(); };
    ops.debuggerOpen = []() { return false; };
    ops.mcpClient = []() { return true; }; // a headless instance is there for its agent
    timeline->Init(std::move(ops), nullptr);
    // It hears what the machine does (core::MachineListener) once main() registers it: every
    // frame is recorded, anything that runs the machine live takes it off the timeline first, and
    // a restored state ends any replay onto it.
}

// What this process does about the machine, where the application has its windows listen.
struct MachineEvents : adm::core::MachineListener
{
    MachineEvents(adm::core::Machine& m, HeadlessConsole& c, Stores& s)
        : machine(m), console(c), stores(s)
    {
    }

    // What Application does after the core has run: the logs are harvested, the run's
    // instructions go into the rolling history (no-op unless configure_cpu_trace_history turned
    // it on), and the source context follows the program's load base.
    void OnMachineRan() override
    {
        auto& emu = machine.Emulator();
        stores.logs.Harvest(emu);
        if (emu.IsCpuTraceEnabled())
            stores.cpuTraceHistory.AppendFrame(emu.GetCpuTracePtr(), emu.GetCpuTraceCount(),
                                               emu.GetTotalFrameCount(), emu.GetFrameStartCycle());
        PushSourceContext(&machine, &stores);
    }
    void OnDebugBreak() override { console.OnDebugBreak(); }
    // A DOS breakpoint or a catch that stopped the machine, and what it carried. The
    // application's console prints it; here the log does.
    void OnDosBreak(const std::string& banner) override
    {
        adm::core::Logger::Info("Debugger: {}", banner);
    }
    // The stop ended a source step's run in the core.
    void OnBreakSwallowed() override { stores.sourceDebug.Rearm(); }
    // A start or a reset invalidates everything keyed to the old machine.
    void OnNewMachine() override
    {
        stores.cpuTraceHistory.Clear();
        stores.logs.OnMachineStopped();
    }

    adm::core::Machine& machine;
    HeadlessConsole& console;
    Stores& stores;
};

// Every whole frame, catch-up batches included, after the frame history: the Exocet proofing
// record. Registered once the MCP server is wanted (a batch run has none of it).
struct FrameEvents : adm::core::MachineListener
{
    explicit FrameEvents(Stores& s) : stores(s) {}
    void OnFrameComplete(uint64_t frame) override
    {
        if (adm::core::PrivateFeatures())
            stores.exocet.OnFrame(frame);
    }
    Stores& stores;
};

// Application::SetupMcpServer for a machine with no windows: the hooks that reach the emulator,
// the console and the stores above. The rest stay null.
adm::core::McpHost MakeMcpHost(HeadlessHost* headless, HeadlessConsole* console, Stores* stores)
{
    adm::core::Machine* machine = &headless->Machine();
    auto emulator = [machine]() -> adm::AmigaEmulator* { return &machine->Emulator(); };

    adm::core::McpHost host;
    host.appVersion = std::string(adm::core::constants::AppVersion);
    host.hasWindows = false;
    host.emulator = emulator;
    host.annotations = &stores->annotations;

    // Execution control and breakpoints, shared with the console's host.
    adm::headless::WireHeadlessHostHooks(host, *headless);
    auto* bps = &machine->Breakpoints();
    // The full watchpoint API and its log, as the application wires them.
    adm::core::WireWatchpointHostHooks(host, bps);
    // The blitter, register-write and disk logs and the audio taps, as the application wires
    // them.
    adm::core::WireLogHostHooks(host, &stores->logs);
    adm::core::WireFrameHistoryHostHooks(host, &stores->timeline);
    host.reverse = adm::core::MakeReverseHooks(&stores->reverse);
    adm::core::WireGuestDebugHostHooks(host, &stores->guestDebug);
    // Symbols, source lines and line coverage over the program's debug info, and the source-level
    // debugger, as the application wires them.
    {
        adm::core::ProgramDebugSources sources;
        sources.program = &stores->program;
        sources.debugInfo = [stores]() { return stores->program.Resolve({}); };
        sources.emulator = emulator;
        sources.history = &stores->cpuTraceHistory;
        sources.placedContext = [stores]() { return stores->sourceContext; };
        adm::core::WireProgramDebugHostHooks(host, std::move(sources));
    }
    host.programSymbols = [machine, stores]() {
        SyncSourceContext(machine, stores);
        return stores->programSymbols;
    };
    host.source = stores->sourceDebug.MakeHooks();
    // No Scrubber: the call-stack view slices the flame at the last traced instruction.
    host.getProfile = [machine, stores](const adm::core::ProfileQuery& q) {
        auto* emu = &machine->Emulator();
        if (!machine->IsRunning())
            return adm::core::ProfileSnapshot{};
        SyncSourceContext(machine, stores);
        return stores->profile.Snapshot(q, *emu, machine->IsPaused(), stores->sourceContext,
                                        std::nullopt);
    };
    // Paula as the core has it; no Audio Channels window, so no scopes and nobody's mute/solo.
    host.getPaulaState = [emulator]() {
        auto* emu = emulator();
        return emu && emu->IsGameLoaded()
                   ? adm::core::BuildPaulaState(*emu, emu->IsMuted(), emu->GetAudioChannelMask())
                   : adm::core::PaulaStateSnapshot{};
    };
    host.getCrassProfile = [emulator]() -> adm::core::CrassProfileStats {
        auto* emu = emulator();
        return emu ? emu->GetCrassProfileStats() : adm::core::CrassProfileStats{};
    };
    host.getExocetMemory = [emulator]() {
        auto* emu = emulator();
        return emu ? emu->GetExocetMemory() : adm::core::ExocetMemoryState{};
    };
    host.exocetSession = [stores]() { return &stores->exocet; };
    // The loaded disk's filesystem, as the application's active document gives it.
    host.activeDiskDocument = [stores]() {
        adm::core::DiskDocumentAccess access;
        if (stores->disk.IsMounted()) {
            access.volume = &stores->disk.Volume();
            access.searcher = &stores->disk.Searcher();
            access.path = stores->disk.Path();
            access.volumeName = stores->disk.VolumeName();
            access.packers = &stores->disk.Packers();
            access.packersKnown = false; // no identify jobs run here
        }
        return access;
    };
    host.rip = stores->disk.MakeRipHost([stores]() { return &stores->ripTools; });
    host.consoleBusy = [console]() { return console->ToolJobsPending(); };
    host.takeConsoleLateOutput = [console]() { return console->TakeLateOutput(); };
    host.getExocet = [headless, stores, emulator]() {
        adm::core::ExocetSnapshot s;
        if (auto* emu = emulator())
            s.block = emu->GetExocetBlock();
        if (headless->HasDocument()) {
            s.pack = stores->exocetPack;
            s.packError = stores->exocetError;
            s.documentPath = headless->DocumentPath();
        }
        if (stores->exocet.Activity().Rows())
            s.activity = stores->exocet.Activity().ToJson();
        return s;
    };
    host.getWatchpointLog = [bps](int slot, int limit, bool clear) {
        return bps->GetWatchpointLog(slot, limit, clear);
    };
    host.armDiskBreak = [bps](int access, int cyl, int side, int sector, uint32_t addrLo,
                              uint32_t addrHi) {
        return bps->ArmDiskBreak(access, cyl, side, sector, addrLo, addrHi);
    };

    // save_state / load_state / import_state came with WireHeadlessHostHooks; this is the store
    // they fill.
    host.states = &machine->States();
    host.activeDocumentPath = [headless]() { return headless->DocumentPath(); };

    host.execConsole = [console](const std::string& cmd) {
        return console->RunCommandCapture(cmd);
    };

    // One document: the disk image that boots. Loading replaces it, so there is never an
    // unsaved one to protect and force means nothing.
    host.loadDocument = [headless, stores](const std::string& path, bool /*force*/,
                                           bool /*reloadIfOpen*/) {
        std::string error;
        if (LoadHeadlessDocument(headless, stores, path, error))
            return true;
        adm::core::Logger::Error("MCP: load_document: {}", error);
        return false;
    };
    host.listDocuments = [headless]() -> std::vector<std::string> {
        if (!headless->HasDocument())
            return {};
        return {headless->DocumentPath()};
    };
    host.runDocument = [headless](int idx) {
        if (idx == 0 && headless->HasDocument())
            headless->Start();
    };
    host.closeDocument = [headless, machine, stores](int idx,
                                                     bool /*force: nothing here is ever unsaved*/) {
        if (idx != 0 || !headless->HasDocument())
            return false;
        headless->CloseDocument();
        stores->program.ClearDebugInfo();
        PushSourceContext(machine, stores);
        stores->exocetPack.reset();
        stores->exocetError.clear();
        stores->exocet.SetPack(nullptr, {}, {});
        stores->disk.Unmount();
        return true;
    };
    // The application marks its memory windows stale; the breakpoints' memory is what is left.
    host.onStateChanged = [machine]() { machine->Breakpoints().MarkNeedsRefresh(); };

    host.memorySnapshots = &stores->memorySnapshots;
    host.cpuTraceHistory = &stores->cpuTraceHistory;
    // trace_library_calls and the DOS breakpoints (add_dos_breakpoint), on the stores the
    // application keeps for them. The LVO names come from the tables in assets/.
    host.libraryTracer = &stores->libraryTracer;
    host.dosBreakpoints = &machine->DosBreaks();
    host.catches = &machine->Catches();
    if (!stores->libraryTracer.LoadNameTables())
        adm::core::Logger::Warn("MCP: assets/amiga_lvos.json not loaded - trace_library_calls "
                                "will only see functions listed in amiga_lvo_args.json");
    if (!stores->libraryTracer.LoadArgTables())
        adm::core::Logger::Warn("MCP: assets/amiga_lvo_args.json not loaded - library calls will "
                                "trace without decoded arguments");

    host.execReaders = [emulator]() { return adm::core::MakeEmulatorExecReaders(emulator()); };
    host.memoryRegions = [emulator]() {
        std::vector<adm::core::AddressRegion> out;
        for (const auto& r : emulator()->GetMemoryRegions())
            out.push_back({r.amigaAddr, r.size, r.name, r.writable});
        return out;
    };
    host.liveMemoryRegions = [emulator]() {
        std::vector<adm::core::LiveMemoryRegion> out;
        for (const auto& r : emulator()->GetMemoryRegions())
            out.push_back({r.amigaAddr, r.size, r.hostPtr, r.name, r.writable});
        return out;
    };
    // A session value lives in the emulator's own layer above the model preset. There are no
    // saved preferences here for persist to write.
    host.setCoreOption = [machine, emulator](const std::string& key, const std::string& value,
                                             bool persist) -> json {
        if (persist)
            return {{"error", "persist is unavailable: peekaboo-headless keeps no preferences"}};
        auto* emu = emulator();
        const std::string previous = emu->GetEffectiveCoreVariable(key);
        emu->SetSessionVariable(key, value);
        json r{{"ok", true},           {"key", key},
               {"previous", previous}, {"effective", emu->GetEffectiveCoreVariable(key)},
               {"scope", "session"},   {"running", machine->IsRunning()}};
        if (!value.empty())
            r["value"] = value;
        else
            r["cleared"] = true;
        r["note"] = "the core reads options on its next update: some take effect at once, the "
                    "machine's shape (CPU, memory, chipset, Kickstart) on the next start or reset";
        return r;
    };
    host.customRegName = [console](uint32_t offset) { return console->CustomRegisterName(offset); };
    host.customRegDesc = [console](uint32_t offset) {
        return console->CustomRegisterDescription(offset);
    };

    return host;
}

// The presented frame, as the screenshot tool would write it.
adm::core::picture::Image CaptureFrame(adm::AmigaEmulator* emu)
{
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!emu->CaptureFrameRGBA(rgba, w, h))
        return {};
    return adm::core::picture::FromRgba(rgba, w, h);
}

// A picture of another size fitted to the first clip frame's: cropped, or padded with black.
std::vector<uint8_t> FitRgba(const std::vector<uint8_t>& rgba, int w, int h, int toW, int toH)
{
    if (w == toW && h == toH)
        return rgba;
    std::vector<uint8_t> out(static_cast<size_t>(toW) * toH * 4, 0);
    for (int y = 0; y < std::min(h, toH); ++y)
        std::copy_n(&rgba[static_cast<size_t>(y) * w * 4],
                    static_cast<size_t>(std::min(w, toW)) * 4,
                    &out[static_cast<size_t>(y) * toW * 4]);
    for (size_t i = 3; i < out.size(); i += 4)
        out[i] = 255;
    return out;
}

// What a batch run records besides the last picture: clips, the core's audio, Paula's voices,
// and how long each frame took.
class BatchMedia
{
public:
    bool Clipping() const { return !m_gifPath.empty() || !m_apngPath.empty(); }

    bool Start(adm::AmigaEmulator& emu, const Options& o, std::string& error)
    {
        m_gifPath = o.gif;
        m_apngPath = o.apng;
        m_clipEvery = o.clipEvery;
        m_rate = emu.GetTargetFps() > 55.0 ? 60 : 50;
        if (!o.audio.empty() &&
            !emu.StartAudioRecording(adm::AmigaEmulator::AudioTap::Core, o.audio, 0.0, error))
            return false;
        m_audio = !o.audio.empty();
        if (!o.stems.empty()) {
            if (!emu.HasAudioDebug()) {
                error = "this core does not trace Paula's voices (--stems)";
                return false;
            }
            // On the core's clock, as --audio is: each frame its colour clocks' worth (883.4 a
            // 313-line PAL one).
            const double fps = emu.GetTargetFps();
            if (!m_stems.Open(std::filesystem::u8path(o.stems), 44100,
                              adm::core::StemsSamplesPerFrame(44100, fps), error,
                              adm::core::StemsColourClockHz(fps)))
                return false;
            emu.SetAudioTraceForCapture(true);
        }
        m_benchmark = o.benchmark;
        // Every frame's trace, the catch-up frames of a turbo batch included, or the voices
        // would have holes.
        if (m_stems.IsOpen())
            emu.SetHarvestEveryFrame(true);
        if (m_audio || m_stems.IsOpen() || m_benchmark)
            emu.SetFrameObserver([this, &emu](uint64_t) { OnFrame(emu); });
        return true;
    }

    void ClipFrame(adm::AmigaEmulator& emu)
    {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        if (!emu.CaptureFrameRGBA(rgba, w, h) || w <= 0 || h <= 0)
            return;
        if (!m_clipW) {
            m_clipW = w;
            m_clipH = h;
            const int delayCs = static_cast<int>(m_clipEvery * 100 / m_rate);
            if (!m_gifPath.empty() && !m_gif.Begin(m_gifPath, w, h, std::max(delayCs, 2)))
                m_clipError = "cannot write " + m_gifPath;
            if (!m_apngPath.empty())
                m_apng.Begin(std::filesystem::u8path(m_apngPath), w, h,
                             static_cast<uint16_t>(m_clipEvery), static_cast<uint16_t>(m_rate));
        }
        const auto fitted = FitRgba(rgba, w, h, m_clipW, m_clipH);
        if (m_gif.IsActive())
            m_gif.WriteFrame(fitted.data(), m_clipW, m_clipH);
        if (m_apng.IsActive())
            m_apng.WriteFrame(fitted.data(), m_clipW, m_clipH);
        ++m_clipFrames;
    }

    // The run is over: close what was written and say what it was.
    bool Finish(adm::AmigaEmulator& emu, const Options& o, double runSeconds, json& result,
                std::string& error)
    {
        Detach(emu);
        if (m_audio) {
            emu.DrainAudioRecorders();
            const auto stats = emu.GetAudioRecordingStats(adm::AmigaEmulator::AudioTap::Core);
            emu.StopAudioRecording(adm::AmigaEmulator::AudioTap::Core);
            result["audio"] = {{"path", o.audio}, {"seconds", stats.seconds}};
        }
        if (m_stems.IsOpen()) {
            const auto frames = m_stems.Frames();
            // Close writes each file's header and its last samples (EMU-14).
            if (!m_stems.Close()) {
                error = "could not finish writing the stems " + o.stems +
                        "_ch0-3.wav (is the disk full?)";
                return false;
            }
            result["stems"] = {{"paths", m_stems.Paths()}, {"seconds", frames / 44100.0}};
        }
        if (!m_clipError.empty()) {
            error = m_clipError;
            return false;
        }
        if (m_gif.IsActive()) {
            m_gif.End();
            result["gif"] = {{"path", m_gifPath}, {"frames", m_clipFrames}};
        }
        if (m_apng.IsActive()) {
            const size_t frames = m_apng.Frames();
            if (!m_apng.End(error))
                return false;
            result["apng"] = {{"path", m_apngPath}, {"frames", frames}};
        }
        if (Clipping() && !m_clipFrames) {
            error = "no clip frame fell inside the run (--clip-from past --frames?)";
            return false;
        }
        if (m_benchmark) {
            result["benchmark"] = Benchmark(o.frames, runSeconds);
            // Which core ran it: a step in speed between two runs is often a new core.
            result["benchmark"]["core"] = emu.GetCoreVersion();
        }
        if (o.rtc)
            result["rtc"] = o.rtc;
        return true;
    }

    // A failed run: nothing more is written, and the emulator lets go of us.
    void Abandon(adm::AmigaEmulator& emu)
    {
        Detach(emu);
        if (m_audio)
            emu.StopAudioRecording(adm::AmigaEmulator::AudioTap::Core);
        m_stems.Close();
        if (m_gif.IsActive())
            m_gif.End();
    }

private:
    void Detach(adm::AmigaEmulator& emu)
    {
        emu.SetFrameObserver(nullptr);
        emu.SetHarvestEveryFrame(false);
        emu.SetAudioTraceForCapture(false);
    }

    void OnFrame(adm::AmigaEmulator& emu)
    {
        if (m_benchmark)
            m_frameTimes.push_back(std::chrono::steady_clock::now());
        if (m_audio)
            emu.DrainAudioRecorders();
        if (m_stems.IsOpen()) {
            std::array<std::vector<adm::core::PaulaStemRecorder::Event>, 4> voices;
            for (int ch = 0; ch < 4; ++ch) {
                int n = 0;
                const auto* ev = emu.GetAudioTrace(ch, n);
                for (int i = 0; ev && i < n; ++i)
                    voices[static_cast<size_t>(ch)].push_back(
                        {ev[i].sample, ev[i].vol, ev[i].cycle});
            }
            m_stems.AddFrame(voices, emu.GetPrevFrameStartCycle(), emu.GetFrameStartCycle());
        }
    }

    json Benchmark(uint64_t frames, double seconds) const
    {
        std::vector<double> ms;
        for (size_t i = 1; i < m_frameTimes.size(); ++i)
            ms.push_back(
                std::chrono::duration<double, std::milli>(m_frameTimes[i] - m_frameTimes[i - 1])
                    .count());
        std::sort(ms.begin(), ms.end());
        auto at = [&](double q) {
            return ms.empty() ? 0.0
                              : ms[std::min(ms.size() - 1, static_cast<size_t>(q * ms.size()))];
        };
        double sum = 0;
        for (double v : ms)
            sum += v;
        const double fps = seconds > 0 ? static_cast<double>(frames) / seconds : 0.0;
        return {{"frames", frames},
                {"seconds", seconds},
                {"fps", fps},
                {"realTime", fps / m_rate},
                {"msPerFrame",
                 {{"avg", ms.empty() ? 0.0 : sum / ms.size()},
                  {"p50", at(0.50)},
                  {"p95", at(0.95)},
                  {"p99", at(0.99)},
                  {"max", ms.empty() ? 0.0 : ms.back()}}}};
    }

    std::string m_gifPath, m_apngPath, m_clipError;
    uint64_t m_clipEvery = 2;
    int m_rate = 50;
    int m_clipW = 0, m_clipH = 0;
    size_t m_clipFrames = 0;
    adm::GifRecorder m_gif;
    adm::core::ApngWriter m_apng;
    bool m_audio = false;
    adm::core::PaulaStemRecorder m_stems;
    bool m_benchmark = false;
    std::vector<std::chrono::steady_clock::time_point> m_frameTimes;
};

// The batch run: boot, run to the frame, write and check the picture. Prints one line of JSON
// to `out` and returns the exit status.
int RunBatch(HeadlessHost& headless, const Options& o, FILE* out)
{
    adm::core::Machine& machine = headless.Machine();
    namespace pic = adm::core::picture;
    json result{{"frames", o.frames}};
    auto finish = [&](int status) {
        result["status"] = status;
        // The error can carry the system's own words (ec.message(), in the ANSI code page on a
        // Windows that is not in English): bytes that are not UTF-8 go out as U+FFFD, where a
        // strict dump would throw with nothing to catch it (DBG-10).
        fmt::print(out, "{}\n", result.dump(-1, ' ', false, json::error_handler_t::replace));
        std::fflush(out);
        machine.Stop();
        return status;
    };

    // Read the reference first: a typo in its name should not cost a run.
    pic::Image reference;
    if (!o.expect.empty()) {
        std::string error;
        if (!pic::LoadImageFile(o.expect, reference, error, o.rawWidth, o.rawHeight)) {
            result["error"] = error;
            return finish(1);
        }
    }
    if (!o.dumpDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(o.dumpDir), ec);
        if (ec) {
            result["error"] = "cannot make " + o.dumpDir + ": " + ec.message();
            return finish(1);
        }
    }
    if (!headless.Start()) {
        result["error"] = "the emulator did not start";
        return finish(1);
    }
    // A .uss on the command line is the machine to run from (P16): restored once it has
    // started, since the start powers it on.
    if (IsUssPath(o.document)) {
        std::string error;
        if (!ImportHeadlessUss(&headless, o.document, error)) {
            result["error"] = "the state did not load: " + error;
            return finish(1);
        }
    }
    auto* emu = &machine.Emulator();

    if (o.blackPalette) {
        // The core fills the palette during the first frame's hard reset, and Kickstart sets
        // the colours it uses much later, so the end of frame 1 is power-on for the palette.
        if (!machine.Run().RunUntilFrame(1, /*turbo=*/true)) {
            result["error"] = "could not run to frame 1";
            return finish(1);
        }
        while (!g_quit && !machine.IsPaused() && machine.IsRunning())
            headless.Step();
        for (uint32_t reg = 0; reg < 32; ++reg)
            emu->WriteCustomRegister(0xDFF180 + reg * 2, 0);
    }

    BatchMedia media;
    if (std::string error; !media.Start(*emu, o, error)) {
        result["error"] = error;
        return finish(1);
    }

    // Stops: the end, every dump, every clip frame, the waveform's arming.
    constexpr uint64_t kNever = ~0ull;
    uint64_t nextDump = o.dumpDir.empty() ? kNever : o.dumpEvery;
    uint64_t nextClip = media.Clipping() ? (o.clipFrom ? o.clipFrom : o.clipEvery) : kNever;
    uint64_t dumped = 0;

    // The waveform is armed two frames before its first: arming turns the DMA record on between
    // two runs, a few lines into a frame, so the next frame is the first it covers whole.
    adm::core::WaveformOptions wave;
    uint64_t waveArm = kNever;
    if (!o.waveform.empty()) {
        wave.path = o.waveform;
        wave.trigger = o.waveformTrigger;
        wave.pc = o.waveformPc;
        wave.line = o.waveformLine;
        wave.hpos = o.waveformHpos;
        wave.frames = o.waveformFrames ? o.waveformFrames : (o.waveformClocks ? 0 : 1);
        wave.clocks = o.waveformClocks;
        const uint64_t span = wave.frames ? wave.frames : 1;
        wave.fromFrame = o.waveformFrom;
        if (!wave.fromFrame)
            wave.fromFrame = wave.trigger != adm::core::WaveTrigger::Now ? 1
                             : o.frames > span                           ? o.frames - span + 1
                                                                         : 1;
        const uint64_t now = emu->GetTotalFrameCount();
        waveArm = wave.fromFrame > now + 2 ? wave.fromFrame - 2 : now;
    }
    auto armWaveform = [&]() {
        std::string error;
        if (!emu->StartWaveform(wave, error)) {
            result["error"] = "waveform: " + error;
            return false;
        }
        waveArm = kNever;
        return true;
    };
    auto abandon = [&]() {
        media.Abandon(*emu);
        if (emu->IsWaveformActive())
            emu->StopWaveform();
    };
    if (waveArm == emu->GetTotalFrameCount() && !armWaveform()) {
        abandon();
        return finish(1);
    }

    const auto runStart = std::chrono::steady_clock::now();
    for (;;) {
        const uint64_t target = std::min({o.frames, nextDump, nextClip, waveArm});
        if (!machine.Run().RunUntilFrame(target, /*turbo=*/true)) {
            result["error"] = fmt::format("could not run to frame {}", target);
            abandon();
            return finish(1);
        }
        while (!g_quit && !machine.IsPaused() && machine.IsRunning())
            headless.Step();
        if (g_quit || !machine.IsRunning()) {
            result["error"] = "interrupted";
            abandon();
            return finish(1);
        }
        if (target == waveArm && !armWaveform()) {
            abandon();
            return finish(1);
        }
        if (target == nextDump) {
            const auto frame = CaptureFrame(emu);
            const auto path = (std::filesystem::u8path(o.dumpDir) /
                               fmt::format("frame_{:06}.png", emu->GetTotalFrameCount()))
                                  .string();
            if (!pic::SavePng(path, frame)) {
                result["error"] = "cannot write " + path;
                abandon();
                return finish(1);
            }
            ++dumped;
            nextDump += o.dumpEvery;
        }
        if (target == nextClip) {
            media.ClipFrame(*emu);
            nextClip += o.clipEvery;
        }
        if (target >= o.frames)
            break;
    }
    const double runSeconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - runStart).count();
    if (dumped)
        result["dumped"] = dumped;
    if (!o.waveform.empty()) {
        // A capture still going when the run ends (its trigger never came, or its bound lies
        // past --frames) is closed with what it has.
        const bool cut = emu->IsWaveformActive();
        const auto ws = cut ? emu->StopWaveform() : emu->GetWaveformStatus();
        json w = adm::core::WaveformStatusJson(ws);
        w["cycleExact"] = emu->IsCpuWaitCycleExact();
        if (cut)
            w["cutShort"] = true;
        result["waveform"] = w;
        if (ws.state == adm::core::WaveState::Failed) {
            result["error"] = "waveform: " + ws.error;
            media.Abandon(*emu);
            return finish(1);
        }
    }
    if (std::string error; !media.Finish(*emu, o, runSeconds, result, error)) {
        result["error"] = error;
        return finish(1);
    }

    const pic::Image capture = CaptureFrame(emu);
    if (capture.Empty()) {
        result["error"] = "no picture";
        return finish(1);
    }
    result["width"] = capture.width;
    result["height"] = capture.height;
    if (!o.screenshot.empty()) {
        if (!pic::SavePng(o.screenshot, capture)) {
            result["error"] = "cannot write " + o.screenshot;
            return finish(1);
        }
        result["screenshot"] = o.screenshot;
    }
    if (reference.Empty())
        return finish(0);

    pic::CompareOptions co;
    co.searchX = o.searchX;
    co.searchY = o.searchY;
    co.offsetX = o.offsetX;
    co.offsetY = o.offsetY;
    co.regionX = o.region[0];
    co.regionY = o.region[1];
    co.regionW = o.region[2];
    co.regionH = o.region[3];
    co.channelTolerance = o.channelTolerance;
    co.maxDiffFraction = o.tolerancePercent / 100.0;
    co.minCoverage = o.coveragePercent / 100.0;
    const auto r = pic::Compare(capture, reference, co);
    result["match"] = r.match;
    result["pixels"] = r.pixels;
    result["differing"] = r.differing;
    result["differingPercent"] = r.fraction * 100.0;
    result["uncovered"] = r.uncovered;
    result["coveragePercent"] = r.coverage * 100.0;
    result["offset"] = {r.dx, r.dy};
    result["scale"] = {r.scaleX, r.scaleY};
    if (!o.diff.empty() && !pic::SavePng(o.diff, pic::DiffImage(capture, reference, r, co))) {
        result["error"] = "cannot write " + o.diff;
        return finish(1);
    }
    return finish(r.match ? 0 : 3);
}

// The one tool that is this executable's own.
json ShutdownTool()
{
    return {{"name", "shutdown"},
            {"description", "End this peekaboo-headless process. The emulator is stopped, nothing "
                            "is saved, and the process exits with status 0 once this call has "
                            "been answered."},
            {"inputSchema", {{"type", "object"}, {"properties", json::object()}}}};
}

} // namespace

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help" || arg == "/?") {
            Usage();
            return 0;
        }
    }

    Options options;
    if (!ParseOptions(argc, argv, options))
        return 2;
    const auto& launch = adm::core::GetLaunchOptions();

    FILE* announce = TakeStdout();

    if (!launch.profileDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(launch.profileDir, ec);
        if (ec) {
            adm::core::Logger::Error("Startup: cannot make the profile directory {}: {}",
                                     launch.profileDir.string(), ec.message());
            return 1;
        }
    }

    // A relative path is relative to where the process was started, not to the executable's
    // directory this is about to move to.
    for (std::string* path :
         {&options.document, &options.screenshot, &options.expect, &options.diff, &options.dumpDir,
          &options.gif, &options.apng, &options.audio, &options.stems, &options.waveform}) {
        if (path->empty())
            continue;
        const auto given = ArgumentPath("the path", *path);
        if (!given)
            return 2;
        std::error_code ec;
        const auto absolute = std::filesystem::absolute(*given, ec);
        if (!ec)
            *path = adm::core::PathToUtf8(absolute);
    }

    // Set CWD to executable directory to ensure assets are found
    if (argc > 0) {
        try {
            std::filesystem::path exePath =
                std::filesystem::canonical(std::filesystem::path(argv[0]));
            if (std::filesystem::exists(exePath)) {
                std::filesystem::current_path(exePath.parent_path());
                adm::core::Logger::Info("Startup: Working directory set to: {}",
                                        std::filesystem::current_path().string());
            }
        } catch (const std::exception& e) {
            adm::core::Logger::Error("Startup: Failed to set CWD to executable directory: {}",
                                     e.what());
        }
    }

    // Verify the emulator core up front: a core that is not our patched PuAE fork fails here
    // with a clear message rather than on a missing symbol later. An absent core is reported
    // by the 'start' tool.
    {
        const std::string corePath = adm::AmigaEmulator::GetDefaultCorePath();
        std::string coreError;
        if (std::filesystem::exists(corePath) &&
            !adm::AmigaEmulator::VerifyCore(corePath, coreError)) {
            adm::core::Logger::Error("Startup: Fatal: {}", coreError);
            return 1;
        }
    }

    HeadlessHost headless;
    adm::core::Machine& machine = headless.Machine();
    Stores stores(&machine);
    // The console's LOAD loads a document as the load_document tool does.
    HeadlessConsole console(&headless, &stores.annotations,
                            [&headless, &stores](const std::string& path, std::string& error) {
                                return LoadHeadlessDocument(&headless, &stores, path, error);
                            });
    // Before any document loads: loading one hands its debug info and its Exocet pack to these.
    const adm::core::Subscription sourceStepFilter = WireSourceDebug(&machine, &stores);
    WireExocet(&headless, &stores);
    {
        // xfd-native and prowiz beside the executable (main made it the working directory).
        std::error_code ec;
        stores.ripTools.Configure(adm::core::RipToolSettings{}, std::filesystem::current_path(ec));
        console.SetRipHost(stores.disk.MakeRipHost([&stores]() { return &stores.ripTools; }));
    }

    MachineEvents events(machine, console, stores);
    const adm::core::Subscription listening = machine.Listen(events);

    if (!launch.model.empty() && !headless.SelectModel(launch.model)) {
        adm::core::Logger::Error("Startup: unknown machine model '{}'", launch.model);
        return 2;
    }
    // The document on the command line, the one load path's way (P16): a .uss is a machine to
    // restore, which a batch run does once its own start has powered the machine on.
    if (!options.document.empty() && !(options.Batch() && IsUssPath(options.document))) {
        std::string error;
        if (!LoadHeadlessDocument(&headless, &stores, options.document, error)) {
            adm::core::Logger::Error("Startup: {}", error);
            return 1;
        }
    }
    if (options.turbo)
        machine.Run().ToggleTurbo();
    if (options.rtc && !machine.Emulator().SetFixedRtc(options.rtc))
        adm::core::Logger::Error("Startup: this core cannot fix the clock (--rtc needs 1.125.0)");

    if (options.Batch()) {
        std::signal(SIGINT, OnSignal);
        std::signal(SIGTERM, OnSignal);
        return RunBatch(headless, options, announce);
    }

    WireFrameTimeline(&machine, &stores.timeline);
    // Every frame, catch-up batches included, as the application's listeners hear them: the
    // frame history, then the Exocet proofing record.
    const adm::core::Subscription timelineListening = machine.Listen(stores.timeline);
    FrameEvents frameEvents(stores);
    const adm::core::Subscription frameListening = machine.Listen(frameEvents);
    {
        adm::core::GuestDebugService::Deps d;
        d.emulator = [&machine]() -> adm::AmigaEmulator* { return &machine.Emulator(); };
        d.checkpoints = &stores.checkpoints;
        d.frameTiming = &stores.frameTiming;
        d.where = [&stores](uint32_t pc) {
            uint32_t offset = 0;
            const auto* sym = adm::core::FindSymbolForAddress(stores.programSymbols, pc, offset);
            if (!sym)
                return std::string{};
            return offset ? fmt::format("{}+${:X}", sym->name, offset) : sym->name;
        };
        d.placeSection = [&stores](int kind, int ordinal, uint32_t base) {
            return stores.program.PlaceGuestSection(kind, ordinal, base);
        };
        d.addBreakpoint = [&machine](uint32_t pc) {
            return machine.Breakpoints().AddBreakpointAt(pc, "PC");
        };
        d.onExit = [&machine]() {
            if (adm::core::GetLaunchOptions().exitOnGuestExit) {
                adm::core::Logger::Info("Guest debug: quitting (--exit-on-guest-exit)");
                g_quit = 1;
            } else if (machine.IsRunning()) {
                machine.Run().SetPaused(true);
            }
        };
        stores.guestDebug.Init(std::move(d));
    }
    stores.reverse.Init([&machine]() -> adm::AmigaEmulator* { return &machine.Emulator(); },
                        &stores.timeline,
                        [&machine]() {
                            std::vector<uint32_t> addresses;
                            for (const auto& entry : machine.Breakpoints().GetEntries()) {
                                if (entry.type != "PC" || !entry.enabled)
                                    continue;
                                if (auto addr = adm::core::ParseHexAddress(entry.address))
                                    addresses.push_back(*addr);
                            }
                            return addresses;
                        });
    adm::core::McpToolHandler handler(MakeMcpHost(&headless, &console, &stores));

    adm::core::McpServer server;
    server.SetManifestProvider([&handler]() {
        json manifest = handler.Manifest();
        manifest.push_back(ShutdownTool());
        return manifest;
    });
    const adm::core::McpServer::ToolDispatch dispatch = [&handler](const std::string& name,
                                                                   const json& args) -> json {
        if (name == "shutdown") {
            g_quit = 1;
            return {{"ok", true}};
        }
        return handler.Handle(name, args);
    };

    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);

    server.Start(*launch.mcpPort, *launch.mcpToken);
    if (!server.IsRunning())
        return 1;
    fmt::print(announce, "peekaboo-headless: MCP listening on 127.0.0.1:{}\n", server.Port());
    std::fflush(announce);

    // A .uss document already started the machine it restored; starting again would power it on.
    if (options.run && !machine.IsRunning() && !headless.Start())
        adm::core::Logger::Error("Startup: failed to start the emulator");

    // One pass of the loop; true when the machine stepped.
    const auto pass = [&]() {
        server.DrainPending(dispatch);
        handler.Tick();
        // The audio taps stage samples in rings that only this thread writes out, paused or not.
        if (machine.IsRunning())
            machine.Emulator().DrainAudioRecorders();
        // What the application does each redraw before the machine steps: an armed loop or a
        // playback replays its next frame, and the recorder's arming follows the agent's ask.
        stores.timeline.AdvancePlayback();
        if (machine.IsRunning())
            stores.timeline.UpdateSettings();
        // The program's guest-debug register writes and its frame timing, as the application
        // takes them once a redraw.
        stores.guestDebug.Service();
        stores.guestDebug.ServiceFrameTiming();
        // Carry a source step on, and report it when it ends.
        stores.sourceDebug.Service();
        // The Exocet session's kit results, file watching and proofing record.
        stores.exocet.Update();
        // xfd-native / prowiz jobs: a finished one prints its lines (the console's late output).
        stores.ripTools.Poll();
        return headless.Step();
    };
    // The last resort (DBG-A2): outside a tool call nothing else catches what a pass throws (the
    // events an agent subscribed to, a pump, the machine's step). It is logged and the loop goes
    // on; passes that keep throwing are no state to go on in, so the process shuts down as the
    // shutdown tool would.
    constexpr int kMaxFailedPasses = 3;
    int failedPasses = 0;
    while (!g_quit) {
        bool stepped = false;
        try {
            stepped = pass();
            failedPasses = 0;
        } catch (const std::exception& e) {
            adm::core::Logger::Error("Headless: the loop threw: {}", e.what());
            if (++failedPasses >= kMaxFailedPasses) {
                adm::core::Logger::Error("Headless: every pass is failing; shutting down");
                g_quit = 1;
            }
        }
        if (!stepped) {
            // Nothing to run: paused, or no machine. Wait for the next request.
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } else if (!machine.Run().IsTurbo()) {
            // The machine paces itself against the wall clock; a frame is due every 20 ms or so.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // The shutdown tool's own answer is on its way out; Stop() lets it finish.
    server.Stop();
    machine.Stop();
    return 0;
}
