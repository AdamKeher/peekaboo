#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "AmigaEmulator.h"
#include "BreakpointModel.h"
#include "DosBreakpoints.h"
#include "MachineRunControl.h"

namespace adm::core {

// What a start asks for.
struct BootRequest
{
    enum class Kind {
        Empty,      // to the Kickstart screen
        Disk,       // `bytes` in DF0
        Executable, // `bytes` as a program, on the boot disk the emulator builds around it
        // From the configuration generated for host directories, hardfiles or a CD drive
        // (AmigaEmulator::NeedsGeneratedConfig). The floppies are the caller's to insert after.
        ConfiguredMounts,
    };
    Kind kind = Kind::Empty;
    std::vector<uint8_t> bytes; // Disk, Executable
    std::string ext = "adf";    // Disk: routes the core's loader (adf, adz, dms, ipf, scp ...)
    std::string name;           // Executable
    // ConfiguredMounts: the user's UAE configuration the generated one is laid over, if any.
    std::optional<std::filesystem::path> baseUaeConfig;
    // The new machine starts unpaused, with no run-until-frame target pending and turbo
    // re-applied. The application's emulator window passes false for its start paths that
    // have always left the run state as it was.
    bool freshRunState = true;
};

// One emulated machine and everything that has to be true of it whatever is drawn around it:
// the emulator, its run control, its breakpoints and DOS breakpoints, the start / stop / reset
// sequences, the break filter and the bookkeeping a new machine needs. The application
// (Application, ui::EmulatorView) and peekaboo-headless each have one.
//
// What a host adds goes through the callbacks here and the hooks of Run(): the window releases
// the mouse on a pause and refuses turbo with a live drive attached, the debugger reports a
// stop, the frame timeline is released before the machine runs. Main thread only, like the
// emulator, and one per process (AmigaEmulator has one instance).
class Machine
{
public:
    Machine();
    ~Machine();
    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;

    // --- Parts ----------------------------------------------------------------------------
    adm::AmigaEmulator& Emulator() { return *m_emulator; }
    const adm::AmigaEmulator& Emulator() const { return *m_emulator; }
    MachineRunControl& Run() { return m_run; }
    const MachineRunControl& Run() const { return m_run; }
    // PC breakpoints, watchpoints and the exception / beam / disk / Copper breaks.
    BreakpointModel& Breakpoints() { return m_breakpoints; }
    // Break when a DOS / exec function is called with a matching argument (DOSBREAK).
    DosBreakpoints& DosBreaks() { return m_dosBreakpoints; }

    bool IsRunning() const { return m_run.IsRunning(); }
    bool IsPaused() const { return m_run.IsPaused(); }

    // --- Lifecycle ------------------------------------------------------------------------
    // Loads the bundled core if none is loaded. A core that is not this build's is refused
    // with the reason rather than loaded to crash on a missing export later.
    bool EnsureCoreLoaded(std::string& outError);
    // Loads the core if it has to, starts the machine the request describes and does what a
    // new machine needs (NotifyStarted). False, with the reason when there is one, if it did
    // not start.
    bool Boot(const BootRequest& request, std::string& outError);
    // Unloads the core. The breakpoints stay, and are set again in the next machine.
    void Stop();
    // Warm boot. False when the emulator had to fall back to a cold restart, which keeps DF0's
    // disk alone: the other drives are the caller's to refill. Notifies either way.
    bool Reset();
    // A new machine exists: breakpoints are re-armed, DOS breakpoints (keyed to library bases
    // that are gone) dropped, and the host told. Boot() and Reset() call it; public for the
    // start routes that still go to the emulator directly (a UAE configuration, a host
    // executable, a WHDLoad launch).
    void NotifyStarted();

    // --- The host's frame -----------------------------------------------------------------
    // At the start of every host frame, before Step(), whatever is drawn: the run control's
    // own start-of-frame work, and the breakpoints' (log-mode hits collected, entries set in a
    // machine that has just started, the list re-read when something changed it).
    void BeginHostFrame();
    // Advances a running, unpaused machine by one host frame's worth of emulated frames and
    // pauses it if a break fired or a run-until-frame target was reached. True if it ran.
    bool Step() { return m_run.Step(); }

    // --- The break filter -----------------------------------------------------------------
    // A debug break is offered to the BeforeBuiltin filter, then the built-in one (a log-mode
    // watchpoint that recorded its hit, an access its watchpoint was told to ignore, a DOS
    // breakpoint whose predicate did not match), then AfterBuiltin. The first to return true
    // swallows the stop and the machine runs on. One filter per stage.
    enum class BreakStage { BeforeBuiltin, AfterBuiltin };
    void SetBreakFilter(BreakStage stage, std::function<bool()> swallow);
    // The built-in filter swallowed a stop.
    void SetOnBreakSwallowed(std::function<void()> cb) { m_onBreakSwallowed = std::move(cb); }

    // --- What the host is told ------------------------------------------------------------
    // The machine stopped by itself: a breakpoint, or a run-until-frame target. The breakpoint
    // model has counted the hit (and removed a one-shot) by then.
    void SetOnDebugBreak(std::function<void()> cb) { m_onDebugBreak = std::move(cb); }
    // A DOS breakpoint is stopping the machine: the line to report it with. Sent from the
    // break filter, before the stop itself is reported.
    void SetOnDosBreak(std::function<void(const std::string&)> cb) { m_onDosBreak = std::move(cb); }
    // After every run of the core - a Step() that advanced, a frame or instruction step - with
    // that run's debug data still in the emulator.
    void SetOnMachineRan(std::function<void()> cb) { m_onMachineRan = std::move(cb); }
    // A new machine: started, or reset. After the built-in bookkeeping.
    void SetOnNewMachine(std::function<void()> cb) { m_onNewMachine = std::move(cb); }

private:
    bool FilterDebugBreak();
    bool BuiltinBreakFilter();

    std::unique_ptr<adm::AmigaEmulator> m_emulator;
    // After m_emulator, which it is given; the breakpoints after the run control, likewise.
    MachineRunControl m_run;
    BreakpointModel m_breakpoints;
    DosBreakpoints m_dosBreakpoints;

    std::function<bool()> m_filterBefore;
    std::function<bool()> m_filterAfter;
    std::function<void()> m_onBreakSwallowed;
    std::function<void()> m_onDebugBreak;
    std::function<void(const std::string&)> m_onDosBreak;
    std::function<void()> m_onMachineRan;
    std::function<void()> m_onNewMachine;
};

// Fills the execution-control and breakpoint hooks that the console's ArHost and the MCP
// server's McpHost share (templated, like the two it calls: the hosts are unrelated structs
// with the same field names). Null `machine` leaves every hook answering "nothing".
template <typename Host> void WireMachineHostHooks(Host& host, Machine* machine)
{
    WireRunControlHostHooks(host, machine ? &machine->Run() : nullptr);
    WireBreakpointHostHooks(host, machine ? &machine->Breakpoints() : nullptr);
}

} // namespace adm::core
