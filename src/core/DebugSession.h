#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "GdbServer.h"
#include "MachineListener.h"
#include "ReverseSession.h"
#include "TimeTravel.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

class BreakpointModel;
class CompiledProgram;
class CpuTraceHistory;
class FrameTimeline;
class Machine;

/**
 * @brief State a GDB debug session carries that is not the wire protocol.
 *
 * Two features, both of which outlive any single RSP packet and neither of which GdbServer can
 * hold itself: the stop-at-entry handshake that halts a launched program before its first
 * instruction, and reverse execution (core/TimeTravel bound to the machine and the timeline),
 * which every front end - GDB, the console, MCP, the CPU window - drives through here.
 *
 * Deliberately not the GDB server, and deliberately not its wiring. SetupGdbServer stays on
 * Application because it binds ~18 ops hooks reaching most of the app; what moved here is the
 * state those hooks read and write.
 *
 * Extracted from Application.
 */
class DebugSession : public MachineListener
{
public:
    // The machine stopped by itself: an attached GDB gets the stop reply it has been waiting
    // for since the last resume. A stop the break filter swallowed never gets here, so log-mode
    // watchpoint hits do not reach GDB either.
    void OnDebugBreak() override;

    /**
     * @brief Supply the collaborators the session drives.
     *
     * All are owned by Application and outlive this object. `reportStop` is how a stop the
     * session itself made (the halt at the program's entry) reaches the debugger's windows; it
     * may be empty.
     */
    void Init(Machine* machine, std::function<void()> reportStop, GdbServer* gdbServer,
              CpuTraceHistory* cpuTraceHistory, FrameTimeline* timeline,
              CompiledProgram* compiledProgram);

    // --- stop on entry ----------------------------------------------------------------

    /**
     * @brief Arm the stop-at-entry handshake for a launched program.
     *
     * @param programPath Host path of the program; its stem is what the log names.
     */
    void ArmStopOnEntry(const std::string& programPath);

    /// Advance the handshake by one frame. Cheap no-op while idle; call it every frame.
    void ServiceStopOnEntry();

    /// Handles the cli_Module watchpoint firing. Returns true to swallow the break and keep
    /// running, which is what the debug-break filter wants - unless a watchpoint of the user's
    /// covers the same write: the trap still does its work, and the stop is the user's to see.
    bool ConsumeStopOnEntryWatch();

    void AbandonStopOnEntry(const std::string& why);

    /// Told when a stop-on-entry handshake ends: at the entry point (ok, its pc) or abandoned
    /// (why). The DAP server needs both: its launch waits for one or the other.
    using EntryListener = std::function<void(bool ok, uint32_t pc, const std::string& why)>;
    void SetEntryListener(EntryListener listener) { m_entryListener = std::move(listener); }

    // --- reverse execution ------------------------------------------------------------

    /// Whether this machine can run backwards at all: a core with patch 1530 and a 68000 or
    /// 68010 CPU. Whether there is history to run back into is checked per operation.
    bool ReverseSupported() const;

    /// Whether a reverse operation can run now; `why` says what is missing when not.
    bool ReverseAvailable(std::string& why) const;

    /// `count` instructions back. Every front end comes through here: GDB `bs`, the console's
    /// RSTEP, MCP reverse_step and the CPU window's < Step.
    bool ReverseStep(uint32_t count, std::string& outError);

    /// Back to the newest earlier hit of one of @p addresses.
    bool ReverseContinue(const std::vector<uint32_t>& addresses, std::string& outError);
    /// The same, to the enabled PC breakpoints of the Breakpoints window.
    bool ReverseContinue(std::string& outError);
    std::vector<uint32_t> EnabledPcBreakpoints();

    /// The last write to [addr, addr + size) before here; see TimeTravel::LastWriter.
    bool LastWriter(uint32_t addr, uint32_t size, bool seek, TimeTravel::WriterResult& out,
                    std::string& outError);

    /// The instruction position now (instructions executed since the core started).
    uint64_t ReversePosition() const;
    /// Whether the last move landed where the PC ring says the machine was.
    bool LastSeekVerified() const { return m_reverse.LastSeekVerified(); }
    /// The reverse half on its own, for the console's and the MCP server's hooks.
    ReverseSession& Reverse() { return m_reverse; }

    // --- stop reporting ---------------------------------------------------------------

    /// Why the machine is halted, in the terms GDB's stop-reply packet understands.
    GdbPacketHandler::StopReason ClassifyGdbStop(uint32_t* outAddr = nullptr);

private:
    /**
     * @brief Phases of the stop-at-entry handshake.
     *
     * Polling for the program's entry point cannot work: whichever thing is polled for -- the
     * seglist, or cli_Module changing -- only becomes visible after LoadSeg returns, and the CLI
     * jumps to the code microseconds of emulated time later, far below the frame granularity
     * available to poll at. The machine has to be *halted* at the decisive moment instead.
     *
     * The decisive moment is the write of the seglist BPTR into the running CLI's cli_Module.
     * A memory watchpoint stops the machine on that write, which happens before the jump, so
     * the value can be read and a breakpoint placed on the entry point with time to spare.
     *
     * Everything this relies on -- ExecBase->ThisTask, pr_CLI, cli_Module -- is fixed by the
     * AmigaOS ABI and identical on 1.3, 2.0, 3.1 and beyond, and none of it touches the
     * chipset, so OCS/ECS/AGA make no difference. Breaking on dos.library/LoadSeg's jump-table
     * vector was tried first and measured never to fire: the CLI reaches the loader by an
     * internal path, so the public vector is never executed.
     */
    enum class StopOnEntryPhase {
        Idle,
        WaitForCli,      // no AmigaDOS CLI yet: Kickstart still booting
        WaitModuleWrite, // watchpoint armed on &cli_Module, waiting for the seglist BPTR
        WaitEntry,       // one-shot armed on the program's first instruction
    };

    BreakpointModel* Breakpoints();
    adm::AmigaEmulator* Emulator() const;
    // Removes the cli_Module trap, by its handle, if it is still set.
    void DropStopOnEntryWatch();

    Machine* m_machine = nullptr;
    std::function<void()> m_reportStop;
    GdbServer* m_gdbServer = nullptr;
    CpuTraceHistory* m_cpuTraceHistory = nullptr;
    FrameTimeline* m_timeline = nullptr;
    // Relocating the hunk map at the entry stop is the compiled target's business, not ours.
    CompiledProgram* m_compiledProgram = nullptr;

    // Stop-on-entry: armed by a debug launch, cleared once the entry breakpoint is placed or
    // the attempt is abandoned. Frames are counted so a program that never produces a seglist
    // (no CLI, took over the machine) gives up instead of polling forever.
    StopOnEntryPhase m_stopOnEntryPhase = StopOnEntryPhase::Idle;
    int m_stopOnEntryFramesLeft = 0;
    uint32_t m_stopOnEntryModuleAddr = 0; // &cli_Module of the CLI that will run the program
    // The cli_Module trap: a watch this session holds in the breakpoint model for itself
    // (AddOwnedWatchpoint), by handle; 0 when none.
    int m_stopOnEntryWatch = 0;
    std::string m_stopOnEntryName; // basename we are waiting for, lowercased
    EntryListener m_entryListener;

    // Reverse execution (core/ReverseSession, which peekaboo-headless owns one of too). The
    // position is the core's instruction count (patch 1530), so there is nothing to anchor or
    // track here: every operation reads where the machine is.
    ReverseSession m_reverse;
};

} // namespace adm::core
