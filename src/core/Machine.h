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
#include "MachineListener.h"
#include "MachineRunControl.h"

namespace adm::core {

// What a start asks for.
struct BootRequest
{
    enum class Kind {
        Empty,          // to the Kickstart screen
        Disk,           // `bytes` in DF0
        Executable,     // `bytes` as a program, on the boot disk the emulator builds around it
        HostExecutable, // the program file at `path`, from a host directory
        UaeConfig,      // the UAE configuration file at `path`
        // From the configuration generated for host directories, hardfiles or a CD drive
        // (AmigaEmulator::NeedsGeneratedConfig). The floppies are the caller's to insert after.
        ConfiguredMounts,
        MountProfile, // from `profile`: a WHDLoad launch, a hardfile document, Apply and Restart
    };
    Kind kind = Kind::Empty;
    std::vector<uint8_t> bytes; // Disk, Executable
    std::string ext = "adf";    // Disk: routes the core's loader (adf, adz, dms, ipf, scp ...)
    std::string name;           // Executable
    std::string path;           // HostExecutable, UaeConfig (UTF-8)
    // ConfiguredMounts: the user's UAE configuration the generated one is laid over, if any.
    std::optional<std::filesystem::path> baseUaeConfig;
    std::optional<EmulatorLaunchProfile> profile; // MountProfile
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
// What a host adds is registered here: listeners for what the machine does (Listen), filters
// that can swallow a debug break (AddBreakFilter) and guards that can refuse turbo
// (AddTurboGuard). The window releases the mouse on a pause and refuses turbo with a live drive
// attached, the debugger reports a stop, the frame timeline is released before the machine
// runs. Main thread only, like the emulator.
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
    // The run state and every operation on it. Its hooks are this machine's to set - a host
    // registers here instead - but for isUserMuted, the host's own mute, which has one owner.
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
    // Loads the core if it has to, starts the machine the request describes, then re-arms the
    // breakpoints, drops the DOS breakpoints (keyed to library bases that are gone) and tells
    // the listeners there is a new machine. False, with the reason when there is one, if it
    // did not start.
    bool Boot(const BootRequest& request, std::string& outError);
    // Unloads the core. The breakpoints stay, and are set again in the next machine.
    void Stop();
    // Warm boot. False when the emulator had to fall back to a cold restart, which keeps DF0's
    // disk alone: the other drives are the caller's to refill. A new machine either way.
    bool Reset();

    // --- The host's frame -----------------------------------------------------------------
    // At the start of every host frame, before Step(), whatever is drawn: the run control's
    // own start-of-frame work, and the breakpoints' (log-mode hits collected, entries set in a
    // machine that has just started, the list re-read when something changed it).
    void BeginHostFrame();
    // Advances a running, unpaused machine by one host frame's worth of emulated frames and
    // pauses it if a break fired or a run-until-frame target was reached. True if it ran.
    bool Step() { return m_run.Step(); }

    // --- What a host registers --------------------------------------------------------------
    // Each returns a handle that takes the registration off again when it is destroyed. A
    // listener, filter or guard may be added or removed from inside a callback.

    // Told what the machine does, after any listener registered earlier.
    [[nodiscard]] Subscription Listen(MachineListener& listener);

    // A debug break is offered to the BeforeBuiltin filters, then the machine's own (a log-mode
    // watchpoint that recorded its hit, an access its watchpoint was told to ignore, a DOS
    // breakpoint whose predicate did not match), then the AfterBuiltin ones; within a stage, in
    // the order they were added. The first to return true swallows the stop, the machine runs
    // on and nobody else is asked.
    enum class BreakStage { BeforeBuiltin, AfterBuiltin };
    [[nodiscard]] Subscription AddBreakFilter(BreakStage stage, std::function<bool()> swallow);

    // Asked before turbo is turned on; any one returning false refuses it.
    [[nodiscard]] Subscription AddTurboGuard(std::function<bool()> allow);

private:
    struct Registry;

    void NotifyNewMachine();
    bool FilterDebugBreak();
    bool BuiltinBreakFilter();

    std::unique_ptr<adm::AmigaEmulator> m_emulator;
    // After m_emulator, which it is given; the breakpoints after the run control, likewise.
    MachineRunControl m_run;
    BreakpointModel m_breakpoints;
    DosBreakpoints m_dosBreakpoints;
    // Shared with the Subscriptions handed out, which may outlive this machine.
    std::shared_ptr<Registry> m_registry;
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
