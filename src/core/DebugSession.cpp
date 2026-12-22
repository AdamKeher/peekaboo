#include "DebugSession.h"

#include <fmt/format.h>
#include <cctype>
#include <filesystem>
#include <string>
#include <vector>

#include "AmigaEmulator.h"
#include "ArMemoryAccess.h"
#include "BreakpointModel.h"
#include "CompiledProgram.h"
#include "CpuTraceHistory.h"
#include "EmulatorMemoryAccess.h"
#include "FrameTimeline.h"
#include "Logger.h"
#include "Machine.h"

namespace adm::core {

namespace {
// How many frames to watch for a launched program's seglist before giving up. A CLI launch
// populates it within a frame or two; a program that took over the machine never will.
// Long enough to cover a Kickstart boot plus the CLI loading the program: measured at roughly
// ten seconds of wall clock on an A500 profile, so 120 frames (~2s) was far too short.
constexpr int kStopOnEntryFrameBudget = 1500;
// Instruction budget for the entry breakpoint. Generous: the CLI still has to return and jump
// to the code, and the one-shot check is a compare per instruction, not a debugger entry.
constexpr uint32_t kStopOnEntryInstructionBudget = 20'000'000;
std::string LowerCopy(std::string text)
{
    for (char& c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

} // namespace

void DebugSession::Init(Machine* machine, std::function<void()> reportStop, GdbServer* gdbServer,
                        CpuTraceHistory* cpuTraceHistory, FrameTimeline* timeline,
                        CompiledProgram* compiledProgram)
{
    m_machine = machine;
    m_reportStop = std::move(reportStop);
    m_gdbServer = gdbServer;
    m_cpuTraceHistory = cpuTraceHistory;
    m_timeline = timeline;
    m_compiledProgram = compiledProgram;
    m_reverse.Init([this]() { return Emulator(); }, timeline,
                   [this]() {
                       std::vector<uint32_t> addresses;
                       if (auto* bps = Breakpoints()) {
                           for (const auto& entry : bps->GetEntries()) {
                               if (entry.type != "PC" || !entry.enabled)
                                   continue;
                               if (auto addr = core::ParseHexAddress(entry.address))
                                   addresses.push_back(*addr);
                           }
                       }
                       return addresses;
                   });
}

void DebugSession::OnDebugBreak()
{
    if (!m_gdbServer)
        return;
    uint32_t stopAddr = 0;
    const auto reason = ClassifyGdbStop(&stopAddr);
    m_gdbServer->NotifyStopped(reason, stopAddr);
}

BreakpointModel* DebugSession::Breakpoints()
{
    return m_machine ? &m_machine->Breakpoints() : nullptr;
}

adm::AmigaEmulator* DebugSession::Emulator() const
{
    return m_machine ? &m_machine->Emulator() : nullptr;
}

void DebugSession::ArmStopOnEntry(const std::string& programPath)
{
    // Wait for Kickstart to finish booting, then break inside dos.library/LoadSeg. Halting
    // the machine at each step is what makes this reliable; see StopOnEntryPhase.
    m_stopOnEntryPhase = StopOnEntryPhase::WaitForCli;
    m_stopOnEntryFramesLeft = kStopOnEntryFrameBudget;
    m_stopOnEntryModuleAddr = 0;
    DropStopOnEntryWatch(); // a launch before the last one finished
    m_stopOnEntryName = LowerCopy(std::filesystem::path(programPath).stem().string());
    Logger::Info("Debugger: stop-on-entry armed for \"{}\"", m_stopOnEntryName);
}

void DebugSession::AbandonStopOnEntry(const std::string& why)
{
    if (m_stopOnEntryPhase == StopOnEntryPhase::Idle)
        return;
    m_stopOnEntryPhase = StopOnEntryPhase::Idle;
    if (auto* emu = Emulator())
        emu->CancelOneShotBreakpoint();
    DropStopOnEntryWatch();
    Logger::Warn("Debugger: stop-on-entry abandoned - {}", why);
    if (m_entryListener)
        m_entryListener(false, 0, why);
}

void DebugSession::DropStopOnEntryWatch()
{
    if (m_stopOnEntryWatch != 0) {
        if (auto* bps = Breakpoints())
            bps->RemoveOwnedStop(m_stopOnEntryWatch);
        m_stopOnEntryWatch = 0;
    }
}

bool DebugSession::ConsumeStopOnEntryWatch()
{
    if (m_stopOnEntryPhase != StopOnEntryPhase::WaitModuleWrite)
        return false;
    auto* emu = Emulator();
    if (!emu)
        return false;

    // The trap is a CPU write watch on the 4 bytes of cli_Module: a write there is what set it
    // off. A read, or an access elsewhere, is some other watchpoint's.
    AmigaEmulator::MemwatchHit hit{};
    if (!emu->GetLastMemwatchHit(hit) || hit.addr < m_stopOnEntryModuleAddr ||
        hit.addr >= m_stopOnEntryModuleAddr + 4 || (hit.rwi != 0 && (hit.rwi & 2) == 0))
        return false; // some other watchpoint
    // A watchpoint of the user's on the same bytes fired on this write too: the trap does its
    // work, and the stop is theirs to see rather than swallowed as the trap's.
    auto* model = Breakpoints();
    const bool swallow = !(model && model->UserWatchCovers(hit.addr, hit.size, hit.rwi));

    // The value written is the seglist BPTR -- but do not take it from the watchpoint. A 68020
    // splits the longword store, so the hit reports only part of it (measured: $000032D9 where
    // the real value was $003032D9, entry $0000CB68 instead of $00C0CB68). Read the longword
    // back instead: the break is delivered at end-of-frame, by which point the storing
    // instruction has completed and memory holds the whole value. hit.val is kept only as a
    // fallback for a core that cannot serve the read.
    core::ArMemoryAccess mem;
    BuildEmulatorMemoryAccess(mem, emu);
    bool readOk = false;
    const uint32_t fromMemory = mem.ReadLong(m_stopOnEntryModuleAddr, &readOk);
    const uint32_t bptr = readOk ? fromMemory : hit.val;
    DropStopOnEntryWatch();
    if (bptr == 0) {
        // The CLI clears cli_Module when a command finishes; that is not our load.
        AbandonStopOnEntry("cli_Module was cleared rather than set (the command exited)");
        return swallow;
    }

    const uint32_t entry = (bptr << 2) + 4;
    // A BPTR that did not survive the read produces an address in no RAM at all, and arming a
    // breakpoint there would just time out later with a misleading complaint about the program.
    bool entryMapped = false;
    for (const auto& region : emu->GetMemoryRegions()) {
        if (entry >= region.amigaAddr && entry < region.amigaAddr + region.size) {
            entryMapped = true;
            break;
        }
    }
    if (!entryMapped) {
        AbandonStopOnEntry(fmt::format("the seglist pointer did not resolve to mapped memory "
                                       "(cli_Module=${:08X}, entry would be ${:08X})",
                                       bptr, entry));
        return swallow;
    }
    if (!emu->ArmOneShotBreakpoint(entry, kStopOnEntryInstructionBudget)) {
        AbandonStopOnEntry("the entry breakpoint could not be armed");
        return swallow;
    }
    m_stopOnEntryPhase = StopOnEntryPhase::WaitEntry;
    Logger::Info("Debugger: stop-on-entry saw the seglist, will halt at ${:08X}", entry);
    return swallow; // ours: the machine runs on to the entry (after the user's stop, if theirs)
}

void DebugSession::ServiceStopOnEntry()
{
    if (m_stopOnEntryPhase == StopOnEntryPhase::Idle)
        return;
    auto* emu = Emulator();
    if (!emu || !emu->HasOneShotBreakpoint()) {
        AbandonStopOnEntry("this core has no one-shot breakpoint support");
        return;
    }
    if (--m_stopOnEntryFramesLeft <= 0) {
        // Distinguish "the program did something we did not expect" from "this core cannot do
        // this on this CPU model". The one-shot check lives in the CPU interpreter loop, and
        // only some loops carry it (see PATCHES.md); on an unhooked loop it stays Armed with
        // its instruction counter stuck at zero, which is a reliable signature. Blaming the
        // program for that would send someone hunting a bug that is not there.
        uint32_t executed = 0;
        const bool armed = m_stopOnEntryPhase == StopOnEntryPhase::WaitEntry &&
                           emu->GetOneShotBreakpointStatus(nullptr, &executed) ==
                               AmigaEmulator::OneShotBreakpointStatus::Armed;
        if (armed && executed == 0) {
            AbandonStopOnEntry("the one-shot breakpoint never advanced, so this CPU model's "
                               "interpreter loop has no ADM hook. Breakpoints and watchpoints "
                               "still work; stop-on-entry and the CPU trace do not. See "
                               "PATCHES.md, \"CPU-loop hooks and CPU-model coverage\".");
            return;
        }
        AbandonStopOnEntry("the program never reached its entry point in time (did it take over "
                           "the machine, or bypass the CLI?)");
        return;
    }

    if (m_stopOnEntryPhase == StopOnEntryPhase::WaitForCli) {
        // Walk to the running CLI. Every offset here is AmigaOS ABI and version-independent;
        // SegListResolver walks the same chain.
        core::ArMemoryAccess mem;
        BuildEmulatorMemoryAccess(mem, emu);
        bool ok = false;
        const uint32_t execBase = mem.ReadLong(4, &ok);
        if (!ok || execBase == 0)
            return;
        const uint32_t task = mem.ReadLong(execBase + 276, &ok); // ExecBase->ThisTask
        if (!ok || task == 0)
            return;
        if (mem.ReadByte(task + 8, &ok) != 13 || !ok)
            return;                                             // NT_PROCESS: not a DOS process yet
        const uint32_t cliBptr = mem.ReadLong(task + 172, &ok); // pr_CLI
        if (!ok || cliBptr == 0)
            return;

        const uint32_t moduleAddr = (cliBptr << 2) + 60; // &cli_Module
        core::WatchpointSpec spec;
        spec.addr = moduleAddr;
        spec.len = 4;
        spec.write = true;
        spec.read = false;
        spec.source = "CPU";
        std::string err;
        auto* bps = Breakpoints();
        const int watch = bps ? bps->AddOwnedWatchpoint(spec, "STOP ON ENTRY", err) : 0;
        if (watch == 0) {
            AbandonStopOnEntry("no free watchpoint slot for the cli_Module trap: " + err);
            return;
        }
        m_stopOnEntryModuleAddr = moduleAddr;
        m_stopOnEntryWatch = watch;
        m_stopOnEntryPhase = StopOnEntryPhase::WaitModuleWrite;
        Logger::Info("Debugger: stop-on-entry watching cli_Module at ${:08X}", moduleAddr);
        return;
    }

    if (m_stopOnEntryPhase != StopOnEntryPhase::WaitEntry)
        return; // WaitModuleWrite is driven by the watchpoint, not by polling

    uint32_t stopPc = 0;
    const auto status = emu->GetOneShotBreakpointStatus(&stopPc, nullptr);
    if (status == AmigaEmulator::OneShotBreakpointStatus::BudgetExpired) {
        AbandonStopOnEntry("the instruction budget ran out before the entry point was reached");
        return;
    }
    if (status != AmigaEmulator::OneShotBreakpointStatus::Hit)
        return;

    // Halted before the program's first instruction executes. Pause for real so it does not run
    // on while a debugger attaches, and relocate now that the seglist exists.
    m_stopOnEntryPhase = StopOnEntryPhase::Idle;
    if (m_machine && !m_machine->IsPaused())
        m_machine->Run().TogglePause();
    std::string err;
    if (m_compiledProgram && m_compiledProgram->RelocateHunkMap(err))
        Logger::Info("Debugger: stopped at entry ${:08X}, {} sections relocated", stopPc,
                     m_compiledProgram->HunkMap().Sections().size());
    else
        Logger::Info("Debugger: stopped at entry ${:08X} (relocation unavailable: {})", stopPc,
                     err);
    // As any stop the machine reports: the hit counted first, then the debugger's windows told.
    if (m_machine)
        m_machine->Breakpoints().OnDebugBreak();
    if (m_reportStop)
        m_reportStop();
    if (m_gdbServer)
        m_gdbServer->NotifyStopped(core::GdbPacketHandler::StopReason::Trap);
    if (m_entryListener)
        m_entryListener(true, stopPc, {});
}

bool DebugSession::ReverseSupported() const { return m_reverse.Supported(); }

bool DebugSession::ReverseAvailable(std::string& why) const { return m_reverse.Available(why); }

uint64_t DebugSession::ReversePosition() const { return m_reverse.Position(); }

bool DebugSession::ReverseStep(uint32_t count, std::string& outError)
{
    return m_reverse.Step(count, outError);
}

bool DebugSession::ReverseContinue(const std::vector<uint32_t>& addresses, std::string& outError)
{
    return m_reverse.Continue(addresses, outError);
}

bool DebugSession::ReverseContinue(std::string& outError) { return m_reverse.Continue(outError); }

std::vector<uint32_t> DebugSession::EnabledPcBreakpoints()
{
    return m_reverse.EnabledPcBreakpoints();
}

bool DebugSession::LastWriter(uint32_t addr, uint32_t size, bool seek,
                              TimeTravel::WriterResult& out, std::string& outError)
{
    return m_reverse.LastWriter(addr, size, seek, out, outError);
}

// Work out why the machine stopped, for GDB's T packet. Uses only the non-destructive
// accessors: IsDebugBreakPending() is read-and-clear and has already been consumed by
// EmulatorView::HandlePostStepStop by the time this runs.
GdbPacketHandler::StopReason DebugSession::ClassifyGdbStop(uint32_t* outAddr)
{
    auto* emu = Emulator();
    if (emu) {
        AmigaEmulator::MemwatchHit hit{};
        if (emu->GetLastMemwatchHit(hit)) {
            if (outAddr)
                *outAddr = hit.addr;
            const bool read = (hit.rwi & 1) != 0;
            const bool write = (hit.rwi & 2) != 0;
            if (read && write)
                return GdbPacketHandler::StopReason::AccessWatch;
            if (read)
                return GdbPacketHandler::StopReason::ReadWatch;
            if (write)
                return GdbPacketHandler::StopReason::WriteWatch;
        }
    }
    // Anything else -- a PC breakpoint, a step, a manual pause -- is a plain trap. Reporting
    // swbreak would tell GDB the PC sits exactly on a breakpoint it placed, which is only
    // reliably true for a bpnode hit, so the conservative answer is the correct one here.
    return GdbPacketHandler::StopReason::Trap;
}

} // namespace adm::core
