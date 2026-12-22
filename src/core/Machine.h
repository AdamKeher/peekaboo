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
#include "Catches.h"
#include "DosBreakpoints.h"
#include "EmulatorStateOps.h"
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
// the emulator, its run control, its breakpoints, DOS breakpoints and catches, its named saved
// states, the start / stop / reset sequences, the break filter and the bookkeeping a new machine
// needs. The application (Application, ui::EmulatorView) and peekaboo-headless each have one.
//
// What a host adds is registered here: listeners for what the machine does (Listen), filters
// that can swallow a debug break (AddBreakFilter), guards that can refuse turbo (AddTurboGuard)
// and caveats on a saved state (AddSaveStateCaveat). The window releases the mouse on a pause
// and refuses turbo with a live drive attached, the debugger reports a stop, the frame timeline
// is released before the machine runs or is restored. Main thread only, like the emulator.
class Machine
{
public:
    // `stateDirectory` is where a saved state is written when it is saved to disk.
    explicit Machine(std::filesystem::path stateDirectory = ProfilePath("states"));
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
    // Break on an event rather than an address: a Guru Meditation, a task switched in
    // (CATCHALERT / CATCHTASK).
    adm::core::Catches& Catches() { return m_catches; }
    // The named saved states, to list and delete. Saving and restoring are SaveState / LoadState.
    EmulatorStateStore& States() { return m_states; }

    bool IsRunning() const { return m_run.IsRunning(); }
    bool IsPaused() const { return m_run.IsPaused(); }

    // --- Lifecycle ------------------------------------------------------------------------
    // Loads the bundled core if none is loaded. A core that is not this build's is refused
    // with the reason rather than loaded to crash on a missing export later.
    bool EnsureCoreLoaded(std::string& outError);
    // Loads the core if it has to, starts the machine the request describes, then re-arms the
    // breakpoints, drops the DOS breakpoints (keyed to library bases that are gone), puts the
    // task catches back to waiting for their task and tells the listeners there is a new
    // machine. False, with the reason when there is one, if it
    // did not start.
    bool Boot(const BootRequest& request, std::string& outError);
    // Unloads the core. The breakpoints stay, and are set again in the next machine.
    void Stop();
    // Warm boot. False when the emulator had to fall back to a cold restart, which keeps DF0's
    // disk alone: the other drives are the caller's to refill. A new machine either way.
    bool Reset();
    // What the last OnNewMachine was about: the core image it is in, and whether that image was
    // made since the machine before.
    const NewMachine& LastNewMachine() const { return m_lastNewMachine; }

    // --- The host's frame -----------------------------------------------------------------
    // At the start of every host frame, before Step(), whatever is drawn: the run control's
    // own start-of-frame work, a new machine told if the emulator made a core image no Boot or
    // Reset here did, and the breakpoints' (log-mode hits collected, entries set in a machine
    // that has just started, the list re-read when something changed it).
    void BeginHostFrame();
    // Advances a running, unpaused machine by one host frame's worth of emulated frames and
    // pauses it if a break fired or a run-until-frame target was reached. True if it ran.
    bool Step() { return m_run.Step(); }

    // --- Saved states -----------------------------------------------------------------------
    // Whole-machine snapshots by name, for the console's STATE and the save_state / load_state
    // tools alike: one store, one set of checks (EmulatorStateOps), one sequence.

    // Saves the running machine as it stood at the start of the current frame. What was saved
    // is in the result, with any caveat - the store's own and those registered with
    // AddSaveStateCaveat - in its warning.
    StateOpResult SaveState(const std::string& name, bool persist);
    // Puts the state called `name` back under the running machine. A state from another core
    // build or another document is refused, and a refusal disturbs nothing. Otherwise the
    // machine is overwritten, the breakpoints are marked to be re-read from the core (the
    // restore may have replaced its tables) and the listeners hear OnStateRestored. The run
    // state is left alone: a paused machine stays paused.
    StateOpResult LoadState(const std::string& name);
    // A UAE state file (.uss) restored onto the running machine and kept in the store as
    // `name` (core::ImportUssState), followed by what LoadState does after a restore.
    UssImportResult ImportUssState(const std::filesystem::path& file, const std::string& name);
    // What is mounted, as the host knows it: recorded with a saved state, and a restore onto
    // anything else is refused. Like Run().isUserMuted it has one owner, the host. Unset, or
    // answering empty, nothing is recorded and nothing is refused on that account.
    void SetDocumentPathSource(std::function<std::string()> source);

    // --- What a host registers --------------------------------------------------------------
    // Each returns a handle that takes the registration off again when it is destroyed. A
    // listener, filter, guard or caveat may be added or removed from inside a callback.

    // Told what the machine does, after any listener registered earlier.
    [[nodiscard]] Subscription Listen(MachineListener& listener);

    // A debug break is offered to the BeforeBuiltin filters, then the machine's own (a log-mode
    // watchpoint that recorded its hit, an access its watchpoint was told to ignore, a catch on
    // its way to the task it waits for, a DOS breakpoint whose predicate did not match), then
    // the AfterBuiltin ones; within a stage, in
    // the order they were added. The first to return true swallows the stop, the machine runs
    // on and nobody else is asked.
    enum class BreakStage { BeforeBuiltin, AfterBuiltin };
    [[nodiscard]] Subscription AddBreakFilter(BreakStage stage, std::function<bool()> swallow);

    // Asked before turbo is turned on; any one returning false refuses it.
    [[nodiscard]] Subscription AddTurboGuard(std::function<bool()> allow);

    // Asked whenever a state has been saved: what it does not capture, as a sentence, or empty.
    // Every answer is added to the result's warning.
    [[nodiscard]] Subscription AddSaveStateCaveat(std::function<std::string()> caveat);

private:
    struct Registry;

    void NotifyNewMachine();
    bool FilterDebugBreak();
    bool BuiltinBreakFilter();

    // Shared with the Subscriptions handed out, which may outlive this machine. First, so it is
    // destroyed last: the run control's hooks and the emulator's frame-complete slot hold it by
    // raw pointer.
    std::shared_ptr<Registry> m_registry;
    std::unique_ptr<adm::AmigaEmulator> m_emulator;
    // After m_emulator, which it is given; the breakpoints after the run control, likewise.
    MachineRunControl m_run;
    BreakpointModel m_breakpoints;
    DosBreakpoints m_dosBreakpoints;
    adm::core::Catches m_catches;
    EmulatorStateStore m_states;
    std::function<std::string()> m_documentPath;
    NewMachine m_lastNewMachine;
    // The core image the last OnNewMachine was sent for.
    uint64_t m_notifiedCoreImage = 0;
};

// Fills the execution-control, breakpoint and saved-state hooks that the console's ArHost and
// the MCP server's McpHost share (templated, like the two it calls: the hosts are unrelated structs
// with the same field names). Null `machine` leaves every hook answering "nothing".
template <typename Host> void WireMachineHostHooks(Host& host, Machine* machine)
{
    WireRunControlHostHooks(host, machine ? &machine->Run() : nullptr);
    WireBreakpointHostHooks(host, machine ? &machine->Breakpoints() : nullptr);
    // Saved states are left unset with no machine: both hosts read that as "unavailable".
    if (machine) {
        host.saveState = [machine](const std::string& name, bool persist) {
            return machine->SaveState(name, persist);
        };
        host.loadState = [machine](const std::string& name) { return machine->LoadState(name); };
        // The MCP server's alone (import_state, profile_state).
        if constexpr (requires { host.importUssState; }) {
            host.importUssState = [machine](const std::filesystem::path& file,
                                            const std::string& name) {
                return machine->ImportUssState(file, name);
            };
        }
        if constexpr (requires { host.refreshBreakpoints; }) {
            host.refreshBreakpoints = [machine]() { machine->Breakpoints().MarkNeedsRefresh(); };
        }
    }
}

} // namespace adm::core
