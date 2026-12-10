#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/AmigaEmulator.h"
#include "core/BreakpointModel.h"
#include "core/DosBreakpoints.h"
#include "core/MachineRunControl.h"

namespace adm::headless {

// The emulator and its run state with no window around them: what ui::EmulatorView is to the
// application, without the drawing. It owns the AmigaEmulator, the one disk image that boots in
// DF0, the machine's run control and its breakpoints, and it is the only thing that advances
// frames - Step() once per main-loop turn, as the application's emulator window steps once per
// redraw.
//
// The run control (pause, turbo, the steps, run-until-frame, the stop handling) is
// core::MachineRunControl and the breakpoints are core::BreakpointModel: the same code the
// application's emulator and Breakpoints windows run, not a copy of it.
class HeadlessMachine
{
public:
    HeadlessMachine();

    adm::AmigaEmulator* GetEmulator() const { return m_emulator.get(); }
    core::MachineRunControl& RunControl() { return m_run; }
    // PC breakpoints, watchpoints and the exception / beam / disk / Copper breaks.
    core::BreakpointModel& Breakpoints() { return m_breakpoints; }
    // Break when a DOS / exec function is called with a matching argument (DOSBREAK).
    core::DosBreakpoints& DosBreakpoints() { return m_dosBreakpoints; }

    // A machine preset by id (A500, A1200, ...). A running machine is restarted as it. False
    // for an unknown id.
    bool SelectModel(const std::string& id);

    // The document: one disk image, read here and booted from DF0 by Start(). Replaces the
    // previous one; a running machine keeps the disk it booted until it is started again.
    bool LoadDocument(const std::string& path, std::string& outError);
    bool HasDocument() const { return !m_documentPath.empty(); }
    const std::string& DocumentPath() const { return m_documentPath; }

    // Loads the core if it is not loaded and boots: the document from DF0 when there is one,
    // else to the Kickstart screen.
    bool Start();
    void Stop();
    void Reset();

    bool IsRunning() const { return m_run.IsRunning(); }
    bool IsPaused() const { return m_run.IsPaused(); }
    void TogglePause() { m_run.TogglePause(); }
    bool IsTurbo() const { return m_run.IsTurbo(); }
    void ToggleTurbo() { m_run.ToggleTurbo(); }

    // Each of these needs a running, paused machine, as in the application.
    void StepFrame() { m_run.StepFrame(); }
    void EndFrame() { m_run.EndFrame(); }
    void StepInstruction() { m_run.StepInstruction(); }
    // False when the instruction was not a call and was simply stepped.
    bool StepOver() { return m_run.StepOver(); }
    // Runs to `targetFrame` and pauses there. False if not running or the target is not ahead.
    bool RunUntilFrame(uint64_t targetFrame, bool turbo)
    {
        return m_run.RunUntilFrame(targetFrame, turbo);
    }

    // One turn of the main loop: advances the machine if it is running and not paused, pauses
    // it if a breakpoint fired or a RunUntilFrame target was reached, and keeps the breakpoints
    // in step with the core. Returns whether it ran, so the caller knows not to sleep on a
    // machine that is at full speed.
    bool Step();

    // After every run of the core - a Step() that advanced, a frame or instruction step - with
    // the frame's debug data still in the emulator.
    void SetOnMachineRan(std::function<void()> cb) { m_onMachineRan = std::move(cb); }
    // The machine stopped by itself: a breakpoint, or a run-until-frame target. The breakpoint
    // model has counted the hit by then.
    void SetOnDebugBreak(std::function<void()> cb) { m_onDebugBreak = std::move(cb); }
    // A new machine: started, or reset.
    void SetOnEmulatorReset(std::function<void()> cb) { m_onEmulatorReset = std::move(cb); }
    // A DOS breakpoint stopped the machine: the line to report it with.
    void SetOnDosBreak(std::function<void(const std::string&)> cb) { m_onDosBreak = std::move(cb); }

private:
    // The break filter: a stop that is not worth surfacing (a log-mode watchpoint that recorded
    // its hit, an access its watchpoint was told to ignore, a DOS breakpoint whose predicate did
    // not match) lets the machine run on.
    bool FilterDebugBreak();
    void NotifyEmulatorReset();

    std::unique_ptr<adm::AmigaEmulator> m_emulator;
    core::MachineRunControl m_run;
    core::BreakpointModel m_breakpoints;
    core::DosBreakpoints m_dosBreakpoints;

    std::string m_documentPath;
    std::vector<uint8_t> m_documentData;
    std::string m_documentExt;

    std::function<void()> m_onMachineRan;
    std::function<void()> m_onDebugBreak;
    std::function<void()> m_onEmulatorReset;
    std::function<void(const std::string&)> m_onDosBreak;
};

// Fills the execution-control and breakpoint hooks that the console's ArHost and the MCP
// server's McpHost share, as ui::WireEmulatorHostHooks does for the application - through the
// same core templates.
template <typename Host> void WireMachineHostHooks(Host& host, HeadlessMachine* machine)
{
    core::WireRunControlHostHooks(host, &machine->RunControl());
    core::WireBreakpointHostHooks(host, &machine->Breakpoints());

    host.stepFrame = [machine]() { machine->StepFrame(); };
    host.endFrame = [machine]() { machine->EndFrame(); };
    host.getFrameCount = [machine]() -> uint64_t {
        return machine->GetEmulator()->GetTotalFrameCount();
    };
    host.startEmulator = [machine]() { machine->Start(); };
    host.stopEmulator = [machine]() {
        if (machine->IsRunning())
            machine->Stop();
    };
}

} // namespace adm::headless
