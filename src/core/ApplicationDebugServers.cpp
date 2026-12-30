#include "Application.h"
#include "EmulatorMemoryAccess.h"

#include "UaeSavestate.h"

#include <GLFW/glfw3.h>
#include "../ui/DmaColors.h"
#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#endif
#include <algorithm>
#include <chrono>
#include <fstream>
#include <limits>
#include <random>
#include <span>
#include <tuple>
#include "FileDialogs.h"

// Font Awesome & ImGui
#include <imgui_internal.h>
#include "ui/IconsFontAwesome6.h"

// nanosvg - SVG parser and rasterizer (implementation provided by nanosvg static lib)
#include <nanosvg.h>
#include <nanosvgrast.h>

#include "CapsImageLoader.h"
#include "Constants.h"
#include "DmsConverter.h"
#include "ExtAdfConverter.h"
#include "HexUtil.h"
#include "IpfConverter.h"
#include "ProfileExport.h"
#include "ProgramDebugHooks.h"
#include "ProgramSymbols.h"
#include "TosecManager.h"
#include "ZipUtils.h"

#include <imgui.h>
#include <zip.h>
#include <filesystem>

#include "AmigaScreenMap.h"
#include "BlitScreenMapper.h"

#include "../ui/views/ARConsoleView.h"
#include "../ui/views/AdvancedFindView.h"
#include "../ui/views/AudioPlayer.h"
#include "../ui/views/BitmapView.h"
#include "../ui/views/BlitterMintermView.h"
#include "../ui/views/BlitterView.h"
#include "../ui/views/BlockEditorView.h"
#include "../ui/views/BlockMapView.h"
#include "../ui/views/BootBlockView.h"
#include "../ui/views/BreakpointsView.h"
#include "../ui/views/ChangeMapView.h"
#include "../ui/views/DebuggerDisassemblyView.h"
#include "../ui/views/DebuggerMemoryView.h"
#include "../ui/views/DebuggerTrainerView.h"
#include "../ui/views/DebuggerView.h"
#include "../ui/views/DiskIoView.h"
#include "../ui/views/DmaStatsView.h"
#include "../ui/views/DmsView.h"
#include "../ui/views/EmulatorView.h"
#include "../ui/views/FileListView.h"
#include "../ui/views/FileViewer.h"
#include "../ui/views/FloppyDiskView.h"
#include "../ui/views/HunkViewer.h"
#include "../ui/views/IdentifyView.h"
#include "../ui/views/ImageViewer.h"
#include "../ui/views/LogView.h"
#include "../ui/views/McpActivityView.h"
#include "../ui/views/MemoryMapView.h"
#include "../ui/views/NDOSView.h"
#include "../ui/views/PanelView.h"
#include "../ui/views/RegisterOpsView.h"
#include "../ui/views/TosecBrowserView.h"
#include "../ui/views/ValidationView.h"
#include "AudioModule.h"
#include "DebugFrame.h"
#include "DebugInline.h"
#include "DebugLines.h"
#include "DebugSymbols.h"
#include "DiskSearcher.h"
#include "DiskValidator.h"
#include "ExocetPack.h"
#include "ExocetSession.h"
#include "HunkParser.h"
#include "Logger.h"
#include "MemoryLocks.h"
#include "MemorySearcher.h"
#include "SegListResolver.h"
#include "TrainerFile.h"

// glfw3native.h re-introduces windows.h; undef the macros that conflict with our method names.
#ifdef _WIN32
#undef CreateDirectory
#undef DeleteFile
#undef MoveFile
#endif

// Second translation unit for Application, holding only SetupGdbServer() and
// SetupMcpServer().
//
// Not a decomposition: these two functions are 843 lines of binding ~87 hooks onto ops
// structs, and the members they reach span most of the class, so no collaborator can own
// them without an interface as wide as Application itself.
// What they can do is compile somewhere
// else. Splitting them out of Application.cpp lets the two halves build in parallel instead of
// serially, which is the whole point of this file.

namespace adm {
namespace core {

// Resolve a caller-supplied window key to its ImGui identity. Accepts the View-menu name, the
// ImGui id, a panel name, or the name of any other live window. Shared by the focus and
// screenshot hooks below.
static std::string ResolveUiWindowId(const ui::UiSources& src, const std::string& window,
                                     std::string& err)
{
    for (const auto& e : src.windows) {
        if (e.name != window && e.imguiId != window)
            continue;
        if (!e.isWindow) {
            err = "'" + window +
                  "' is a draw-list overlay drawn into the emulator window, not a window of its "
                  "own; address the Amiga Emulator window instead";
            return {};
        }
        return e.imguiId;
    }
    for (const auto& p : src.panels)
        if (p.name == window)
            return fmt::format("{}##panel_{:08X}", p.name, p.id);
    if (ImGui::FindWindowByName(window.c_str()))
        return window;
    err = "unknown window: '" + window + "' (call list_windows for the addressable names)";
    return {};
}

void Application::SetupGdbServer()
{
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;

    // Let the Breakpoints window name the source line a PC breakpoint sits on. Resolved on
    // demand rather than stored with the entry: the same program reloaded lands at a different
    // base, and a remembered file:line would then be confidently wrong.
    if (auto* bps = m_debuggerView->GetBreakpointsView()) {
        bps->SetSourceResolver([this](uint32_t addr, std::string& outFile, uint32_t& outLine) {
            const core::DebugLines* lines = GetActiveDebugInfo().lines;
            if (!lines || !lines->IsLoaded())
                return false;
            // Addresses in the UI are runtime; DWARF is link-time. Without the hunk map there
            // is no honest way between the two, so say nothing rather than guess.
            const auto link = m_compiledProgram.HunkMap().ToLink(addr);
            if (!link)
                return false;
            const auto src = lines->ResolveLine(*link);
            if (!src)
                return false;
            outFile = src->file;
            outLine = src->line;
            return true;
        });
    }

    core::GdbTargetOps ops;
    ops.isRunning = [this] { return m_emulatorView && m_emulatorView->IsRunning(); };
    // GdbServer observes the paused flag, it never owns it: EmulatorView remains the single
    // owner of m_isPaused and of the ArmDebugTrace() re-arm path.
    ops.isHalted = [this] { return m_emulatorView && m_emulatorView->IsPaused(); };

    ops.readRegs = [emu](core::GdbRegs& out) {
        if (!emu)
            return false;
        AmigaEmulator::CpuState st{};
        if (!emu->GetCpuState(st))
            return false;
        for (int i = 0; i < 8; ++i) {
            out.d[i] = st.d[i];
            out.a[i] = st.a[i];
        }
        out.pc = st.pc;
        out.sr = st.sr;
        return true;
    };

    ops.writeReg = [emu](int idx, uint32_t value) {
        if (!emu || !emu->HasDebugCommand())
            return false;
        // UAE's own debugger owns register writes; going through its console keeps one code
        // path rather than inventing a second way to poke the CPU.
        std::string name;
        if (idx >= 0 && idx < 8)
            name = "d" + std::to_string(idx);
        else if (idx >= 8 && idx < 15)
            name = "a" + std::to_string(idx - 8);
        else if (idx == 15)
            name = "a7";
        else if (idx == 16)
            name = "sr";
        else if (idx == 17)
            name = "pc";
        else
            return false;
        std::string out;
        return emu->ExecuteDebugCommand(fmt::format("r {} {:x}", name, value), out);
    };

    ops.readMem = [emu](uint32_t addr, uint8_t* out, size_t len, std::vector<bool>* valid) {
        core::ArMemoryAccess mem;
        core::BuildEmulatorMemoryAccess(mem, emu);
        // ArMemoryAccess flags unmapped bytes rather than filling them, which is exactly what
        // lets an 'm' packet answer E01 instead of handing GDB invented zeroes.
        return mem.Read(addr, out, len, valid);
    };

    ops.writeMem = [emu](uint32_t addr, const uint8_t* data, size_t len, std::string& err) {
        core::ArMemoryAccess mem;
        core::BuildEmulatorMemoryAccess(mem, emu);
        return mem.Write(addr, data, len, err);
    };

    // --- reverse execution ------------------------------------------------------------
    ops.canReverse = [this]() {
        // Rebuilt on the core's instruction count (patch 1530): a landing is the position the
        // core stops at, checked against the PC ring, so a reverse step that does not land where
        // the machine was fails instead of returning the wrong machine state. Advertised only
        // where it can work - any CPU on core 1.129.0 or later, a 68000/68010 before that;
        // whether there is history to go back into is reported per packet.
        return m_debugSession.ReverseSupported();
    };
    ops.reverseStep = [this](std::string& outError) {
        return m_debugSession.ReverseStep(1, outError);
    };
    ops.reverseContinue = [this](std::string& outError) {
        return m_debugSession.ReverseContinue(outError);
    };

    // --- breakpoints ------------------------------------------------------------------
    // Routed through the breakpoint model rather than straight to UAE, so a breakpoint GDB sets
    // also appears in Peekaboo's Breakpoints window and can be removed from either side without the
    // two views disagreeing.
    ops.addBreakpoint = [this](uint32_t addr) {
        auto* bps = Breakpoints();
        if (!bps)
            return false;
        const bool added = bps->AddBreakpointAt(addr, "PC");
        // Tag it either way: gdb re-inserts on every resume, and the second insert finds the
        // entry already there. Losing the tag then would make a GDB breakpoint look like one
        // the user set by hand.
        bps->SetBreakpointOrigin(addr, core::BreakpointModel::kOriginGdb);
        return added;
    };
    ops.removeBreakpoint = [this](uint32_t addr) {
        auto* bps = Breakpoints();
        return bps && bps->RemoveEntryAt(addr, "PC");
    };
    ops.addWatchpoint = [this](const core::WatchpointSpec& spec, std::string& outError) {
        auto* bps = Breakpoints();
        if (!bps) {
            outError = "no breakpoints view";
            return -1;
        }
        return bps->AddWatchpoint(spec, outError);
    };
    ops.removeWatchpoint = [this](int slot) {
        return Breakpoints() && Breakpoints()->RemoveWatchpointSlot(slot);
    };

    // --- execution --------------------------------------------------------------------
    // ArmDebugTrace before unpausing is not optional: it sets adm_skip_bp_check so the
    // instruction sitting under a breakpoint executes instead of re-triggering it immediately.
    ops.cont = [this, emu]() {
        if (emu && emu->HasArmDebug())
            emu->ArmDebugTrace();
        if (m_emulatorView && m_emulatorView->IsPaused())
            m_emulatorView->TogglePause();
    };
    ops.stepOne = [this]() {
        if (m_emulatorView)
            m_emulatorView->StepInstruction();
    };
    // Main thread only, like every hook that changes the machine: GdbServer::Pump runs it for a
    // Ctrl-C the socket thread received (TogglePause reaches the core, the run-control
    // listeners and GLFW).
    ops.interrupt = [this]() {
        if (m_emulatorView && m_emulatorView->IsRunning() && !m_emulatorView->IsPaused())
            m_emulatorView->TogglePause();
    };
    ops.stepRange = [this, emu](uint32_t lo, uint32_t hi) {
        if (!m_emulatorView || !emu)
            return false;
        // GDB would otherwise single-step this whole range one packet at a time. On -Ofast code
        // a source-level `next` can span thousands of instructions, so stepping locally until
        // the PC leaves [lo, hi) removes a round-trip per instruction.
        constexpr int kMaxSteps = 200000;
        for (int i = 0; i < kMaxSteps; ++i) {
            AmigaEmulator::CpuState cpu{};
            if (!emu->GetCpuState(cpu))
                return false;
            if (cpu.pc < lo || cpu.pc >= hi)
                return true;
            m_emulatorView->StepInstruction();
            // A breakpoint or watchpoint firing mid-range is a real stop and outranks the
            // range.
            if (emu->IsDebugBreakPending())
                return true;
        }
        // Ran out of budget: report where we are rather than looping forever.
        return true;
    };

    // Relocate the section map against the running process, then answer with whatever GDB
    // needs to place symbols. Done on demand rather than per-frame: the seglist only changes
    // when a program is (re)loaded, and walking it costs a handful of emulated-memory reads.
    ops.monitor = [this, emu](const std::string& command) -> std::string {
        std::string cmd = command;
        while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' '))
            cmd.pop_back();

        if (cmd == "sections" || cmd == "offsets") {
            if (!m_compiledProgram.HunkMap().IsLoaded())
                return "no section map: launch through Peekaboo's VS Code target so the ELF "
                       "is known\n";
            // Once the program has been found, answer from that. The seglist walk starts at
            // ExecBase->ThisTask, and gdb asks with the machine halted wherever attaching caught
            // it -- usually after a demo has taken the system over, when ThisTask is no longer
            // the CLI process that loaded it. Walking again then failed on every poll, and the
            // adapter loaded the symbols at link addresses. A relaunch re-arms the wait, so a
            // previous run's bases are never handed out for the new one.
            std::string err;
            if (!m_compiledProgram.IsLocated() && !m_compiledProgram.RelocateHunkMap(err))
                return "not relocated: " + err + "\n";
            // "offsets" gives the add-symbol-file arguments verbatim, so the adapter can paste
            // them straight into a command; "sections" is the human-readable table.
            if (cmd == "offsets")
                return m_compiledProgram.HunkMap().AddSymbolFileArgs() + "\n";
            return m_compiledProgram.HunkMap().DescribeSections();
        }
        if (cmd.rfind("resolve-line ", 0) == 0) {
            // monitor resolve-line <file>:<line> -- the same audit the MCP tool performs, over
            // the socket the debugger is already attached to.
            const std::string arg = cmd.substr(13);
            const size_t colon = arg.rfind(':');
            if (colon == std::string::npos || colon + 1 >= arg.size())
                return "usage: monitor resolve-line <file>:<line>\n";
            const std::string file = arg.substr(0, colon);
            uint32_t line = 0;
            try {
                line = static_cast<uint32_t>(std::stoul(arg.substr(colon + 1)));
            } catch (...) {
                return "usage: monitor resolve-line <file>:<line>\n";
            }
            const core::DebugLines* lines = GetActiveDebugInfo().lines;
            if (!lines || !lines->IsLoaded())
                return "no debug line table is loaded\n";

            const core::LineLookup lookup = lines->ResolveLineToAddresses(file, line);
            std::string out;
            switch (lookup.status) {
                case core::LineLookupStatus::Exact:
                    out =
                        fmt::format("line {} has code at {} site(s):\n", line, lookup.sites.size());
                    break;
                case core::LineLookupStatus::MovedForward:
                    out = fmt::format("line {} generated no code; nearest is line {}:\n", line,
                                      lookup.resolvedLine);
                    break;
                case core::LineLookupStatus::NoCode:
                    out = fmt::format("line {} generated no code\n", line);
                    break;
                case core::LineLookupStatus::FileUnknown:
                    return fmt::format("no file matching \"{}\" in this build\n", file);
                case core::LineLookupStatus::FileNotCovered:
                    return fmt::format("\"{}\" has no line coverage in this build\n", file);
            }
            for (const core::LineSite& site : lookup.sites) {
                std::string runtime;
                if (auto rt = m_compiledProgram.HunkMap().ToRuntime(site.lo))
                    runtime = fmt::format("  runtime ${:08X}", *rt);
                out += fmt::format("  ${:08X}-${:08X}{}{}\n", site.lo, site.hi, runtime,
                                   site.isStmt ? "  (stmt)" : "");
            }
            if (!lookup.nearbyLines.empty() && lookup.sites.empty()) {
                out += "  lines with code nearby:";
                for (uint32_t n : lookup.nearbyLines)
                    out += fmt::format(" {}", n);
                out += "\n";
            }
            return out;
        }
        if (cmd.rfind("line-coverage ", 0) == 0) {
            // monitor line-coverage <file>:<line> [frame]
            std::string arg = cmd.substr(14);
            uint64_t frame = 0;
            if (const size_t sp = arg.rfind(' '); sp != std::string::npos) {
                try {
                    frame = std::stoull(arg.substr(sp + 1));
                    arg = arg.substr(0, sp);
                } catch (...) {
                    // no trailing frame number; the whole argument is the location
                }
            }
            const size_t colon = arg.rfind(':');
            if (colon == std::string::npos || colon + 1 >= arg.size())
                return "usage: monitor line-coverage <file>:<line> [frame]\n";
            uint32_t line = 0;
            try {
                line = static_cast<uint32_t>(std::stoul(arg.substr(colon + 1)));
            } catch (...) {
                return "usage: monitor line-coverage <file>:<line> [frame]\n";
            }
            if (!m_mcpHandler)
                return "line coverage is unavailable\n";

            const nlohmann::json r = m_mcpHandler->Handle(
                "line_coverage",
                nlohmann::json{{"file", arg.substr(0, colon)}, {"line", line}, {"frame", frame}});
            if (r.contains("error"))
                return r["error"].get<std::string>() + "\n";

            std::string out =
                fmt::format("line {}: {} hit(s) across {} of {} stretch(es)\n",
                            r.value("requestedLine", 0u), r.value("totalHits", 0ull),
                            r.value("executedSites", 0ull), r.value("siteCount", 0ull));
            for (const auto& site : r.value("sites", nlohmann::json::array())) {
                out += fmt::format("  ${}-${}  hits {}{}", site.value("lo", std::string{}),
                                   site.value("hi", std::string{}), site.value("hits", 0ull),
                                   site.value("isStmt", false) ? "  (stmt)" : "");
                if (site.contains("inlineStack")) {
                    out += "  [";
                    bool first = true;
                    for (const auto& fn : site["inlineStack"]) {
                        if (!first)
                            out += " > ";
                        out += fn.get<std::string>();
                        first = false;
                    }
                    out += "]";
                }
                out += "\n";
            }
            if (r.contains("hint"))
                out += "  note: " + r["hint"].get<std::string>() + "\n";
            return out;
        }
        if (cmd == "reset") {
            if (auto* e = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr) {
                e->Reset();
                return "reset\n";
            }
            return "no emulator\n";
        }
        return "unknown monitor command: " + cmd +
               "\nsupported: sections, offsets, resolve-line <file>:<line>, "
               "line-coverage <file>:<line> [frame], reset\n";
    };

    m_gdbServer.SetTargetOps(std::move(ops));

    const auto& prefs = m_userPrefs.Get();
    const auto& launch = GetLaunchOptions();
    if (prefs.gdbEnabled || launch.gdbPort) {
        if (!m_gdbServer.Start(launch.gdbPort.value_or(prefs.gdbPort)))
            Logger::Warn("GdbServer: could not start - {}", m_gdbServer.LastError());
    }
}

void Application::SetupDapServer()
{
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    const SourceDebugHooks hooks = MakeSourceDebugHooks();

    core::DapTargetOps ops;
    // Observes the paused flag like GdbServer, never owns it (the two-masters rule).
    ops.isRunning = [this] { return m_emulatorView && m_emulatorView->IsRunning(); };
    ops.isHalted = [this] { return m_emulatorView && m_emulatorView->IsPaused(); };
    ops.cpuName = [emu]() -> std::string {
        core::CpuExtendedState ext;
        if (emu && emu->HasCpuExtState() && emu->GetCpuExtState(ext))
            return std::to_string(ext.cpuModel);
        return "68000";
    };

    // --- machine state ------------------------------------------------------------------
    ops.readRegs = [emu](core::GdbRegs& out) {
        AmigaEmulator::CpuState st{};
        if (!emu || !emu->GetCpuState(st))
            return false;
        for (int i = 0; i < 8; ++i) {
            out.d[i] = st.d[i];
            out.a[i] = st.a[i];
        }
        out.pc = st.pc;
        out.sr = st.sr;
        return true;
    };
    ops.writeReg = [emu](int idx, uint32_t value) {
        if (!emu || !emu->HasDebugCommand())
            return false;
        // GDB numbering, through UAE's console like the GDB server's register writes.
        static const char* const kNames[] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "a0",
                                             "a1", "a2", "a3", "a4", "a5", "a6", "a7", "sr", "pc"};
        if (idx < 0 || idx > 17)
            return false;
        std::string out;
        return emu->ExecuteDebugCommand(fmt::format("r {} {:x}", kNames[idx], value), out);
    };
    ops.readMem = [emu](uint32_t addr, uint8_t* out, size_t len, std::vector<bool>* valid) {
        core::ArMemoryAccess mem;
        core::BuildEmulatorMemoryAccess(mem, emu);
        return mem.Read(addr, out, len, valid);
    };
    ops.writeMem = [emu](uint32_t addr, const uint8_t* data, size_t len, std::string& err) {
        core::ArMemoryAccess mem;
        core::BuildEmulatorMemoryAccess(mem, emu);
        return mem.Write(addr, data, len, err);
    };
    ops.vectorBase = [emu]() -> uint32_t {
        // VBR is movec[10] (UAE's m2cregs[] order); a 68000 has none and its table is at 0.
        constexpr int kVbr = 10;
        core::CpuExtendedState ext;
        if (emu && emu->HasCpuExtState() && emu->GetCpuExtState(ext) &&
            (ext.movecValid & (1u << kVbr)) != 0)
            return ext.movec[kVbr];
        return 0;
    };

    // --- breakpoints ------------------------------------------------------------------
    // Through BreakpointsView like GDB's, so a DAP breakpoint shows in the Breakpoints window
    // (tagged DAP) and one set there is never taken out from under the user.
    ops.addBreakpoint = [this](uint32_t addr, const core::DapBreakCondition& c, std::string& err) {
        auto* bps = Breakpoints();
        if (!bps) {
            err = "the Breakpoints window is unavailable";
            return core::DapBreakAdd::Failed;
        }
        for (const auto& info : bps->ListPcBreakpoints())
            if (info.addr == addr)
                return core::DapBreakAdd::AlreadyThere;
        const bool plain = !c.enabled && c.ignoreCount == 0;
        const bool added = plain ? bps->AddBreakpointAt(addr, "PC")
                                 : bps->AddSmartBreakpointAt(addr, c.enabled, c.operand, c.oper,
                                                             c.value, c.mask, c.ignoreCount, false);
        if (!added) {
            err = fmt::format("no breakpoint could be set at ${:08X} (all slots in use?)", addr);
            return core::DapBreakAdd::Failed;
        }
        bps->SetBreakpointOrigin(addr, core::BreakpointModel::kOriginDap);
        return core::DapBreakAdd::Added;
    };
    ops.removeBreakpoint = [this](uint32_t addr) {
        auto* bps = Breakpoints();
        return bps && bps->RemoveEntryAt(addr, "PC");
    };
    ops.isPcBreakpoint = [this](uint32_t addr) {
        auto* bps = Breakpoints();
        if (!bps)
            return false;
        for (const auto& info : bps->ListPcBreakpoints())
            if (info.addr == addr && info.enabled)
                return true;
        return false;
    };
    // The console's EB mask: DAP changes only the bits it set itself.
    ops.exceptionMask = [this]() -> uint64_t {
        auto* bps = Breakpoints();
        return bps ? bps->GetExceptionMask() : 0;
    };
    ops.setExceptionMask = [this](uint64_t mask) {
        if (auto* bps = Breakpoints())
            bps->SetExceptionMask(mask);
    };

    // --- source level -----------------------------------------------------------------
    // The line tables behind these are whichever the session has: DWARF, hunk LINE or stabs,
    // all served through the source-debug context, the same readers the MCP tools use.
    ops.resolveLocation = hooks.resolveLocation;
    ops.lineAt = [this](uint32_t pc) -> std::optional<core::DapSourcePos> {
        const SourceDebugContext& ctx = m_debuggerView->GetSourceDebugContext();
        if (!ctx.lines)
            return std::nullopt;
        const auto link = ctx.ToLink(pc);
        if (!link)
            return std::nullopt;
        const auto row = ctx.lines->RowAt(*link);
        if (!row)
            return std::nullopt;
        return core::DapSourcePos{row->file, row->line};
    };
    ops.callStack = [this](std::vector<core::DapFrame>& out, std::string& why) {
        // Once a stop (the handler caches the frames): the symbol table refreshes at most once
        // a second otherwise, and the entry stop comes before the first refresh after the load.
        m_debuggerView->GetProgramSymbols(true);
        core::UnwindResult result;
        std::string region;
        if (!m_debuggerView->ComputeLiveCallStack(result, region)) {
            why = "the machine is not stopped";
            return false;
        }
        for (const auto& f : result.frames)
            out.push_back({f.pc, f.sp, f.name, f.file, f.line, f.inlined});
        if (out.empty()) {
            why = "the unwinder found no frames";
            return false;
        }
        return true;
    };
    ops.locals = hooks.locals;
    ops.evaluate = hooks.evaluate;
    ops.disassemble = [emu](uint32_t addr, core::DapInstruction& out) {
        char mnemo[128] = {}, hex[64] = {};
        uint32_t next = 0;
        if (!emu || !emu->Disassemble(addr, mnemo, sizeof(mnemo), hex, sizeof(hex), next))
            return false;
        out.text = mnemo;
        out.bytes = hex;
        out.next = next;
        return true;
    };
    ops.symbolAt = [this](uint32_t addr, std::string& name, uint32_t& offset) {
        // Code labels only. Each section of a vasm ELF starts at link address 0, and until the
        // section map covers a symbol it is placed by link address alone: at the entry stop
        // the chip section's ptv_mailbox sat at _start's address and named the frame.
        constexpr uint32_t kMaxDistance = 0x10000;
        const core::ProgramSymbol* best = nullptr;
        for (const auto& sym : m_debuggerView->GetProgramSymbols()) {
            if (!sym.address || *sym.address > addr || sym.kind == core::ProgramSymbol::Kind::Data)
                continue;
            const uint32_t d = addr - *sym.address;
            if (d > kMaxDistance || (sym.size != 0 && d >= sym.size))
                continue; // too far, or past the end of a sized function
            if (!best || *sym.address > *best->address)
                best = &sym;
        }
        if (!best)
            return false;
        name = best->name;
        offset = addr - *best->address;
        return true;
    };
    ops.consoleCommand = [this](const std::string& command) -> std::string {
        auto* console = m_debuggerView->GetConsoleView();
        return console ? console->RunCommandCapture(command) : "the console is unavailable\n";
    };
    ops.outputLinesAfter = [emu](uint64_t after, std::vector<std::string>& out) -> uint64_t {
        if (!emu)
            return 0;
        std::vector<std::pair<uint64_t, std::string>> lines;
        const uint64_t newest = emu->GetSerialLinesAfter(after, lines);
        for (auto& [seq, text] : lines)
            out.push_back(std::move(text));
        return newest;
    };

    // --- execution --------------------------------------------------------------------
    ops.cont = [this, emu]() {
        // ArmDebugTrace first, as for GDB: the instruction under a breakpoint must execute
        // rather than re-trigger it.
        if (emu && emu->HasArmDebug())
            emu->ArmDebugTrace();
        if (m_emulatorView && m_emulatorView->IsPaused())
            m_emulatorView->TogglePause();
    };
    ops.interrupt = [this]() {
        if (m_emulatorView && m_emulatorView->IsRunning() && !m_emulatorView->IsPaused())
            m_emulatorView->TogglePause();
    };
    ops.stepInstruction = [this]() {
        if (m_emulatorView)
            m_emulatorView->StepInstruction();
    };
    ops.stepOverInstruction = [this]() { return m_emulatorView && m_emulatorView->StepOver(); };
    ops.stepOutInstruction = [this]() -> std::string {
        return m_emulatorView ? m_emulatorView->StepOut() : "the emulator is not running";
    };
    ops.sourceStep = [this](core::SourceStepKind kind, std::string& err) {
        return BeginSourceStep(kind, err);
    };
    ops.stepActive = hooks.stepActive;
    ops.hasLineInfo = [this]() {
        SyncSourceDebugContext();
        return HasSourceLines();
    };
    ops.canReverse = [this]() { return m_debugSession.ReverseSupported(); };
    ops.reverseStep = [this](std::string& err) { return m_debugSession.ReverseStep(1, err); };
    ops.reverseContinue = [this](std::string& err) { return m_debugSession.ReverseContinue(err); };

    // --- launch -----------------------------------------------------------------------
    // The same path as POST /api/run, always with stop-on-entry: the handler re-resolves its
    // breakpoints at the entry point (the program is not in memory before) and runs on itself
    // when the client did not ask to stop there.
    ops.launch = [this](const std::string& program, bool focus, std::string& err) {
        PeekabooRunRequest request;
        request.program = program;
        request.focus = focus;
        request.stopOnEntry = true;
        request.generation = m_httpServer.NextRunGeneration();
        return RunCompiledProgram(request, err);
    };
    ops.fileExists = [](const std::string& path) {
        std::error_code ec;
        return std::filesystem::is_regular_file(std::filesystem::u8path(path), ec) && !ec;
    };

    m_dapServer.SetTargetOps(std::move(ops));
    m_debugSession.SetEntryListener([this](bool ok, uint32_t pc, const std::string& why) {
        m_dapServer.NotifyEntry(ok, pc, why);
    });

    const auto& prefs = m_userPrefs.Get();
    const auto& launch = GetLaunchOptions();
    if (prefs.dapEnabled || launch.dapPort) {
        if (!m_dapServer.Start(launch.dapPort.value_or(prefs.dapPort)))
            Logger::Warn("DapServer: could not start - {}", m_dapServer.LastError());
    }
}

core::ReverseHooks Application::MakeReverseHooks()
{
    return core::MakeReverseHooks(&m_debugSession.Reverse());
}

void Application::SetupMcpServer()
{
    auto* view = m_emulatorView.get();
    auto emulator = [view]() -> adm::AmigaEmulator* {
        return view ? view->GetEmulator() : nullptr;
    };

    core::McpHost host;
    host.appVersion = std::string(adm::core::constants::AppVersion);
    host.emulator = emulator;
    host.annotations = m_debuggerView->GetAnnotations();

    // Execution control + breakpoint/watchpoint hooks are shared verbatim with the AR
    // console host and with peekaboo-headless (core/Machine.h); MCP-specific hooks follow.
    core::WireMachineHostHooks(host, m_machine.get());

    host.stepFrame = [view]() {
        if (view)
            view->StepFrame();
    };
    host.getFrameCount = [emulator]() -> uint64_t {
        auto* emu = emulator();
        return emu ? emu->GetTotalFrameCount() : 0;
    };

    // Full watchpoint API (range / read / execute / log mode), shared with the console and
    // with peekaboo-headless.
    core::WireWatchpointHostHooks(host, Breakpoints());
    host.getWatchpointLog = [this](int slot, int limit, bool clear) {
        auto* bps = Breakpoints();
        return bps ? bps->GetWatchpointLog(slot, limit, clear) : std::vector<core::WatchpointHit>{};
    };
    host.programSymbols = [this]() { return m_debuggerView->GetProgramSymbols(true); };
    // get_frame_timing, get_checkpoints and guest_debug, as peekaboo-headless wires them.
    core::WireGuestDebugHostHooks(host, &m_guestDebug);
    host.source = MakeSourceDebugHooks();
    host.reverse = MakeReverseHooks();

    // save_state / load_state / import_state came with WireMachineHostHooks; this is the store
    // they fill.
    host.states = &m_machine->States();
    host.activeDocumentPath = [this]() { return ActiveDocumentPath(); };

    host.execConsole = [this](const std::string& cmd) -> std::string {
        if (auto* console = m_debuggerView->GetConsoleView())
            return console->RunCommandCapture(cmd);
        return "console unavailable";
    };
    host.consoleBusy = [this]() {
        auto* console = m_debuggerView->GetConsoleView();
        return console && console->ToolJobsPending();
    };
    host.takeConsoleLateOutput = [this]() -> std::string {
        auto* console = m_debuggerView->GetConsoleView();
        return console ? console->TakeLateOutput() : std::string();
    };

    host.getProfile = [this](const core::ProfileQuery& q) {
        return m_debuggerView->GetProfileSnapshot(q);
    };

    // getBlitLog, blitProfiler, getRegLog, getDiskLog, getAudioStats, audioRecord - the same
    // wiring peekaboo-headless uses.
    core::WireLogHostHooks(host, m_machineLogs.get());

    host.getCrassProfile = [this]() -> core::CrassProfileStats {
        auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
        return emu ? emu->GetCrassProfileStats() : core::CrassProfileStats{};
    };

    host.exocetSession = [this]() { return m_exocet.get(); };
    host.getExocet = [this]() {
        core::ExocetSnapshot s;
        if (auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr)
            s.block = emu->GetExocetBlock();
        if (auto* doc = GetActiveDocument()) {
            s.pack = doc->exocet;
            s.packError = doc->exocetError;
            s.documentPath = doc->currentFilePath;
        }
        if (m_exocet && m_exocet->Activity().Rows())
            s.activity = m_exocet->Activity().ToJson();
        return s;
    };

    host.getExocetMemory = [this]() {
        auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
        return emu ? emu->GetExocetMemory() : core::ExocetMemoryState{};
    };

    // The frame-history transport, wired as peekaboo-headless wires it.
    core::WireFrameHistoryHostHooks(host, &m_timeline);
    host.getPaulaState = [this] { return m_debuggerView->BuildPaulaSnapshot(); };
    host.armDiskBreak = [this](int access, int cyl, int side, int sector, uint32_t addrLo,
                               uint32_t addrHi) {
        return ArmDiskBreak(access, cyl, side, sector, addrLo, addrHi);
    };

    host.loadDocument = [this](const std::string& path, bool force, bool reloadIfOpen) {
        return LoadDocumentExternal(path, force, reloadIfOpen);
    };
    host.listDocuments = [this]() {
        std::vector<std::string> paths;
        paths.reserve(m_documents.size());
        for (const auto& d : m_documents)
            paths.push_back(d->currentFilePath);
        return paths;
    };
    host.runDocument = [this](int idx) {
        if (idx < 0 || idx >= static_cast<int>(m_documents.size()))
            return;
        SwitchActiveDocument(m_documents[static_cast<size_t>(idx)].get());
        RunAdf();
    };
    host.closeDocument = [this](int idx, bool force) -> bool {
        if (idx < 0 || idx >= static_cast<int>(m_documents.size()))
            return false;
        auto* doc = m_documents[static_cast<size_t>(idx)].get();
        if (doc->HasUnsavedChanges() && !force)
            return false;
        QueueCloseDocument(doc);
        return true;
    };

    // --- Reverse-engineering tools -----------------------------------------
    // These share the stores Application owns, so the console, the UI and MCP
    // all see the same snapshots, history and breakpoint rules.
    host.memorySnapshots = &m_memorySnapshots;
    host.cpuTraceHistory = &m_cpuTraceHistory;
    host.libraryTracer = &m_libraryTracer;
    host.dosBreakpoints = &m_machine->DosBreaks();
    host.catches = &m_machine->Catches();

    // LVO names come from the generated table the disassembly annotator already
    // uses; the argument metadata is a hand-maintained companion. Both are
    // optional — without them calls are reported by offset and without decoded
    // arguments, which is worth saying out loud rather than failing silently.
    if (!m_libraryTracer.LoadNameTables())
        Logger::Warn("MCP: assets/amiga_lvos.json not loaded — trace_library_calls will "
                     "only see functions listed in amiga_lvo_args.json");
    if (!m_libraryTracer.LoadArgTables())
        Logger::Warn("MCP: assets/amiga_lvo_args.json not loaded — library calls will trace "
                     "without decoded arguments");

    host.execReaders = [this]() { return MakeExecReaders(); };
    host.memoryRegions = [this]() {
        std::vector<core::AddressRegion> out;
        if (auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr)
            for (const auto& r : emu->GetMemoryRegions())
                out.push_back({r.amigaAddr, r.size, r.name, r.writable});
        return out;
    };
    host.liveMemoryRegions = [this]() {
        std::vector<core::LiveMemoryRegion> out;
        if (auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr)
            for (const auto& r : emu->GetMemoryRegions())
                out.push_back({r.amigaAddr, r.size, r.hostPtr, r.name, r.writable});
        return out;
    };
    // A session value lives in the emulator's own layer above the user's settings, so a model
    // change or a Preferences apply (both rewrite the user layer) cannot drop it; persist writes
    // the user layer and the saved preferences, as the dialog does.
    host.setInputConfig = [this](const core::InputConfig& cfg, bool persist) {
        if (m_emulatorView)
            m_emulatorView->SetInputConfig(cfg, persist);
    };
    host.setCoreOption = [this](const std::string& key, const std::string& value,
                                bool persist) -> nlohmann::json {
        auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
        if (!emu)
            return {{"error", "no emulator"}};
        const std::string previous = emu->GetEffectiveCoreVariable(key);
        emu->SetSessionVariable(key, persist ? std::string{} : value);
        if (persist) {
            auto saved = m_userPrefs.Get().emulatorSettings;
            if (value.empty()) {
                saved.erase(key);
                emu->ClearUserVariable(key);
            } else {
                saved[key] = value;
                emu->SetUserVariable(key, value);
            }
            m_userPrefs.SetEmulatorSettings(saved);
        }
        nlohmann::json r{{"ok", true},
                         {"key", key},
                         {"previous", previous},
                         {"effective", emu->GetEffectiveCoreVariable(key)},
                         {"scope", persist ? "saved" : "session"},
                         {"running", m_emulatorView->IsRunning()}};
        if (!value.empty())
            r["value"] = value;
        else
            r["cleared"] = true;
        r["note"] = "the core reads options on its next update: some take effect at once, the "
                    "machine's shape (CPU, memory, chipset, Kickstart) on the next start or reset";
        return r;
    };
    // attach_symbols, resolve_symbol, resolve_source_line, load_binary's hunk debug info, the
    // profile export's line sources, line_coverage and debug_symbols_info, as peekaboo-headless
    // wires them.
    {
        core::ProgramDebugSources sources;
        sources.program = &m_compiledProgram;
        sources.debugInfo = [this]() { return GetActiveDebugInfo(); };
        sources.emulator = emulator;
        sources.history = &m_cpuTraceHistory;
        sources.placedContext = [this]() {
            return m_debuggerView ? m_debuggerView->GetSourceDebugContext()
                                  : core::SourceDebugContext{};
        };
        core::WireProgramDebugHostHooks(host, std::move(sources));
    }
    host.customRegName = [this](uint32_t offset) -> std::string {
        auto* console = m_debuggerView ? m_debuggerView->GetConsoleView() : nullptr;
        return console ? console->CustomRegisterName(offset) : std::string{};
    };
    host.customRegDesc = [this](uint32_t offset) -> std::string {
        auto* console = m_debuggerView ? m_debuggerView->GetConsoleView() : nullptr;
        return console ? console->CustomRegisterDescription(offset) : std::string{};
    };
    host.activeDiskDocument = [this]() {
        core::DiskDocumentAccess access;
        if (auto* doc = GetActiveDocument()) {
            access.volume = &doc->volume;
            access.searcher = doc->diskSearcher.get();
            access.path = doc->currentFilePath;
            access.volumeName =
                doc->volume.IsMounted() ? doc->volume.GetDiskInfo().name : std::string{};
            access.packers = &doc->packers;
            access.packersKnown = m_xfdUsable && m_userPrefs.Get().identifyPackers;
        }
        return access;
    };
    host.rip = MakeArRipHost();

    // Session control (mirror the AR console START/STOP/EF commands).
    host.startEmulator = [this]() { RunAdf(); };
    host.stopEmulator = [view]() {
        if (view && view->IsRunning())
            view->Stop();
    };
    host.endFrame = [view]() {
        if (view)
            view->EndFrame();
    };
    host.onStateChanged = [this]() {
        if (m_debuggerView)
            m_debuggerView->MarkMemoryRegionsDirty();
    };

    // --- Peekaboo's own UI ---------------------------------------------------
    // These reach the host application rather than the guest. All of them run on the main
    // thread inside McpServer::DrainPending, which is called at the top of RunFrame - before
    // any window has been submitted this frame. That is exactly when ImGui dock state may be
    // mutated, and exactly when the default framebuffer must NOT be read (hence the deferred
    // AppCapture).

    host.getUiLayout = [this]() { return ui::BuildLayoutSnapshot(MakeUiSources()); };

    host.setWindowOpen = [this](const std::string& window, bool open, std::string& err) {
        const ui::UiSources src = MakeUiSources();
        for (const auto& e : src.windows) {
            if (e.name != window && e.imguiId != window)
                continue;
            if (!e.openPtr) {
                err = "'" + window + "' has no open flag";
                return false;
            }
            *e.openPtr = open;
            return true;
        }
        for (const auto& p : src.panels) {
            if (p.name != window)
                continue;
            if (p.permanent && !open) {
                err = "panel '" + window + "' is permanent and cannot be closed";
                return false;
            }
            if (p.openPtr)
                *p.openPtr = open;
            return true;
        }
        err = "unknown window: '" + window + "' (call list_windows for the addressable names)";
        return false;
    };

    host.focusWindow = [this](const std::string& window, std::string& err) {
        const std::string id = ResolveUiWindowId(MakeUiSources(), window, err);
        if (id.empty())
            return false;
        ImGui::SetWindowFocus(id.c_str());
        ui::FocusContainingPanels(id.c_str());
        return true;
    };

    host.dockWindow = [this](const core::UiDockRequest& req, std::string& err) {
        return ui::ApplyDockRequest(req, MakeUiSources(), err);
    };

    host.requestAppCapture = [this](const core::UiCaptureRequest& req, std::string& err) {
        if (!m_appCapture.Request(req)) {
            err = "a capture is already in flight";
            return false;
        }
        return true;
    };
    host.pollAppCapture = [this]() { return m_appCapture.Take(); };

    host.windowRect = [this](const std::string& window, core::UiCaptureRequest& out,
                             std::string& err) {
        const std::string id = ResolveUiWindowId(MakeUiSources(), window, err);
        if (id.empty())
            return false;
        if (!ui::FindWindowRect(id.c_str(), out.x, out.y, out.w, out.h)) {
            err = "'" + window +
                  "' has never been submitted, so it has no position yet; open_window it first";
            return false;
        }
        out.wholeApp = false;
        return true;
    };

    host.listWorkspaces = [this]() {
        std::vector<std::string> names;
        for (const auto& ws : m_workspaceManager.GetWorkspaces())
            names.push_back(ws.name);
        return names;
    };
    host.getScreenProfile = [this]() { return std::string(ScreenProfileKey(GetScreenProfile())); };
    host.setScreenProfile = [this](const std::string& key, std::string& err) {
        const auto profile = ParseScreenProfile(key);
        if (!profile) {
            err = "unknown screen profile: '" + key + "' (hires or lores)";
            return false;
        }
        SetScreenProfile(*profile);
        return true;
    };
    host.workspaceHasOwnLayout = [this](const std::string& name) {
        return m_workspaceManager.HasLayout(name, GetScreenProfile());
    };
    host.loadWorkspace = [this](const std::string& name, std::string& err) {
        if (!m_workspaceManager.FindWorkspace(name)) {
            err = "unknown workspace: '" + name + "'";
            return false;
        }
        LoadWorkspace(name);
        return true;
    };
    host.saveWorkspace = [this](const std::string& name, std::string& err) {
        if (name.empty()) {
            err = "workspace name must not be empty";
            return false;
        }
        SaveWorkspace(name);
        return true;
    };

    host.getUiLog = [this](int limit, const std::string& level) {
        core::UiLogSnapshot snap;
        if (m_logView)
            snap = m_logView->Snapshot(limit, level);
        return snap;
    };
    host.getImguiIni = []() { return ui::SaveImGuiIni(); };

    host.injectUiInput = [this](const core::UiInputEvent& ev, std::string& err) {
        core::UiInputEvent resolved = ev;
        if (resolved.kind == core::UiInputEvent::Kind::Key &&
            !ui::ParseImGuiKeyName(resolved.keyName, resolved.key)) {
            err = "unknown key name: '" + resolved.keyName +
                  "'; use ImGui names such as F5, Enter, Escape, LeftArrow, Keypad0";
            return false;
        }
        m_uiInput.Push(resolved);
        return true;
    };
    host.uiInputBusy = [this]() { return m_uiInput.Busy(); };

    m_mcpHandler = std::make_unique<core::McpToolHandler>(std::move(host));
    m_mcpActivityView = std::make_unique<ui::McpActivityView>(m_mcpHandler.get());
    m_mcpActivityView->Restore(m_userPrefs.Get().showMcpActivity);

    core::McpToolHandler* handler = m_mcpHandler.get();
    m_mcpServer.SetManifestProvider([handler]() { return handler->Manifest(); });

    const auto& prefs = m_userPrefs.Get();
    const auto& launch = GetLaunchOptions();
    // A port or token given on the command line is this launch's only: it is not written back.
    if (prefs.mcpEnabled || launch.mcpPort || launch.mcpToken) {
        const int port = launch.mcpPort.value_or(prefs.mcpPort);
        std::string token = launch.mcpToken.value_or(prefs.mcpToken);
        if (token.empty()) {
            token = GenerateMcpToken();
            if (token.empty()) {
                // The server rejects every request without a token (fail closed), so starting
                // it would only produce confusing 401s.
                Logger::Error("MCP: server not started — no auth token available");
                return;
            }
            if (!launch.mcpPort)
                m_userPrefs.SetMcpSettings(true, prefs.mcpPort, token);
        }
        m_mcpServer.Start(port, token);
    }
}

} // namespace core
} // namespace adm
