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

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include "HeadlessConsole.h"
#include "HeadlessHost.h"
#include "core/AddressDescriber.h"
#include "core/AmigaEmulator.h"
#include "core/Constants.h"
#include "core/CpuTraceHistory.h"
#include "core/EmulatorMemoryAccess.h"
#include "core/EmulatorStateStore.h"
#include "core/LaunchOptions.h"
#include "core/LibraryCallTracer.h"
#include "core/Logger.h"
#include "core/McpServer.h"
#include "core/McpToolHandler.h"
#include "core/MemoryAnnotations.h"
#include "core/MemorySnapshotStore.h"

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
        "Usage: peekaboo-headless --mcp-token T [options] [disk image]\n\n"
        "Runs the emulator and the MCP tool server with no window. The disk image, if given,\n"
        "is the document the 'start' tool boots from DF0.\n\n"
        "Options:\n"
        "  --mcp-port N      MCP tool server port on 127.0.0.1. 0, the default, takes a free\n"
        "                    one.\n"
        "  --mcp-token T     MCP token, sent by clients as X-Peekaboo-Token. Required.\n"
        "  --profile DIR     Keep the memory annotations and saved states in DIR (created if\n"
        "                    missing) instead of next to the exe.\n"
        "  --model ID        Select a machine preset (e.g. A500) before running.\n"
        "  --turbo           Run flat out instead of at the machine's own speed.\n"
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
};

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
            launch.profileDir = std::filesystem::absolute(std::filesystem::u8path(argv[++i]));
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
        } else if (arg == "--turbo") {
            options.turbo = true;
        } else if (arg == "--run") {
            options.run = true;
        } else if (!arg.empty() && arg[0] != '-' && options.document.empty()) {
            options.document = arg;
        } else {
            fmt::print(stderr, "peekaboo-headless: unknown or incomplete option '{}'\n", arg);
            return false;
        }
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
    adm::core::MemoryAnnotations annotations;
    adm::core::EmulatorStateStore states;
    adm::core::MemorySnapshotStore memorySnapshots;
    adm::core::CpuTraceHistory cpuTraceHistory;
    adm::core::LibraryCallTracer libraryTracer;
};

// What this process does about the machine, where the application has its windows listen.
struct MachineEvents : adm::core::MachineListener
{
    MachineEvents(adm::core::Machine& m, HeadlessConsole& c, Stores& s)
        : machine(m), console(c), stores(s)
    {
    }

    // What Application does once per redraw after the core has run: the frame's instructions
    // go into the rolling history. No-op unless configure_cpu_trace_history turned it on.
    void OnMachineRan() override
    {
        auto& emu = machine.Emulator();
        if (emu.IsCpuTraceEnabled())
            stores.cpuTraceHistory.AppendFrame(emu.GetCpuTracePtr(), emu.GetCpuTraceCount(),
                                               emu.GetTotalFrameCount(), emu.GetFrameStartCycle());
    }
    void OnDebugBreak() override { console.OnDebugBreak(); }
    // A DOS breakpoint that stopped the machine, and what the call carried. The application's
    // console prints it; here the log does.
    void OnDosBreak(const std::string& banner) override
    {
        adm::core::Logger::Info("Debugger: {}", banner);
    }
    // A start or a reset invalidates everything keyed to the old machine.
    void OnNewMachine() override { stores.cpuTraceHistory.Clear(); }

    adm::core::Machine& machine;
    HeadlessConsole& console;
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
    host.emulator = emulator;
    host.annotations = &stores->annotations;

    // Execution control and breakpoints, shared with the console's host.
    adm::headless::WireHeadlessHostHooks(host, headless);
    auto* bps = &machine->Breakpoints();
    // The full watchpoint API and its log, as the application wires them.
    adm::core::WireWatchpointHostHooks(host, bps);
    host.getWatchpointLog = [bps](int slot, int limit, bool clear) {
        return bps->GetWatchpointLog(slot, limit, clear);
    };
    host.refreshBreakpoints = [bps]() { bps->MarkNeedsRefresh(); };
    host.armDiskBreak = [bps](int access, int cyl, int side, int sector, uint32_t addrLo,
                              uint32_t addrHi) {
        return bps->ArmDiskBreak(access, cyl, side, sector, addrLo, addrHi);
    };

    host.states = &stores->states;
    host.activeDocumentPath = [headless]() { return headless->DocumentPath(); };

    host.execConsole = [console](const std::string& cmd) {
        return console->RunCommandCapture(cmd);
    };

    // One document: the disk image that boots. Loading replaces it, so there is never an
    // unsaved one to protect and force means nothing.
    host.loadDocument = [headless](const std::string& path, bool /*force*/, bool /*reloadIfOpen*/) {
        std::string error;
        if (headless->LoadDocument(path, error))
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

    host.memorySnapshots = &stores->memorySnapshots;
    host.cpuTraceHistory = &stores->cpuTraceHistory;
    // trace_library_calls and the DOS breakpoints (add_dos_breakpoint), on the stores the
    // application keeps for them. The LVO names come from the tables in assets/.
    host.libraryTracer = &stores->libraryTracer;
    host.dosBreakpoints = &machine->DosBreaks();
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

    // A relative disk image is relative to where the process was started, not to the
    // executable's directory this is about to move to.
    if (!options.document.empty()) {
        std::error_code ec;
        const auto absolute =
            std::filesystem::absolute(std::filesystem::u8path(options.document), ec);
        if (!ec)
            options.document = absolute.string();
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
    Stores stores;
    HeadlessConsole console(&headless, &stores.states, &stores.annotations);

    MachineEvents events(machine, console, stores);
    const adm::core::Subscription listening = machine.Listen(events);

    if (!launch.model.empty() && !headless.SelectModel(launch.model)) {
        adm::core::Logger::Error("Startup: unknown machine model '{}'", launch.model);
        return 2;
    }
    if (!options.document.empty()) {
        std::string error;
        if (!headless.LoadDocument(options.document, error)) {
            adm::core::Logger::Error("Startup: {}", error);
            return 1;
        }
    }
    if (options.turbo)
        machine.Run().ToggleTurbo();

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

    if (options.run && !headless.Start())
        adm::core::Logger::Error("Startup: failed to start the emulator");

    while (!g_quit) {
        server.DrainPending(dispatch);
        if (!headless.Step()) {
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
