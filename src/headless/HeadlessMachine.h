#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/AmigaEmulator.h"

namespace adm::headless {

// The emulator and its run state with no window around them: what ui::EmulatorView is to the
// application, without the drawing. It owns the AmigaEmulator, the one disk image that boots in
// DF0, and the pause / turbo / run-until-frame state, and it is the only thing that advances
// frames - Step() once per main-loop turn, as EmulatorView::StepEmulator() is called once per
// redraw.
//
// The control logic is EmulatorView's (TogglePause, StepFrame, RunUntilFrame, StepOver,
// HandlePostStepStop ...), kept in step with it by hand: that class cannot be linked without
// Dear ImGui.
class HeadlessMachine
{
public:
    HeadlessMachine();

    adm::AmigaEmulator* GetEmulator() const { return m_emulator.get(); }

    // A machine preset by id (A500, A1200, ...). A running machine is restarted as it. False
    // for an unknown id.
    bool SelectModel(const std::string& id);

    // The document: one disk image, read here and booted from DF0 by Start(). Replaces the
    // previous one; a running machine keeps the disk it booted until it is started again.
    bool LoadDocument(const std::string& path, std::string& outError);
    bool HasDocument() const { return !m_documentPath.empty(); }
    const std::string& DocumentPath() const { return m_documentPath; }

    // Loads the core if it is not loaded and boots: the document from DF0 when there is one,
    // else to the Kickstart screen. EmulatorView::PowerOn().
    bool Start();
    void Stop();
    void Reset();

    bool IsRunning() const;
    bool IsPaused() const { return m_isPaused; }
    void TogglePause();
    bool IsTurbo() const { return m_isTurbo; }
    void ToggleTurbo();

    // Each of these needs a running, paused machine, as in the application.
    void StepFrame();
    void EndFrame();
    void StepInstruction();
    // False when the instruction was not a call and was simply stepped.
    bool StepOver();
    // Runs to `targetFrame` and pauses there. False if not running or the target is not ahead.
    bool RunUntilFrame(uint64_t targetFrame, bool turbo);

    // One turn of the main loop: advances the machine if it is running and not paused, then
    // pauses it if a breakpoint fired or a RunUntilFrame target was reached. Returns whether it
    // ran, so the caller knows not to sleep on a machine that is at full speed.
    bool Step();

    // After every run of the core - a Step() that advanced, a frame or instruction step - with
    // the frame's debug data still in the emulator.
    void SetOnMachineRan(std::function<void()> cb) { m_onMachineRan = std::move(cb); }
    // The machine stopped by itself: a breakpoint, or a run-until-frame target.
    void SetOnDebugBreak(std::function<void()> cb) { m_onDebugBreak = std::move(cb); }
    // A new machine: started, or reset.
    void SetOnEmulatorReset(std::function<void()> cb) { m_onEmulatorReset = std::move(cb); }

private:
    void FinishSteppedFrame();
    void HandlePostStepStop();
    void ApplyTurbo();
    void MachineRan();

    std::unique_ptr<adm::AmigaEmulator> m_emulator;

    std::string m_documentPath;
    std::vector<uint8_t> m_documentData;
    std::string m_documentExt;

    bool m_isPaused = false;
    bool m_isTurbo = false;
    bool m_advancedLastStep = false; // the last Step() ran the machine
    // RunUntilFrame: pause when the emulated frame counter reaches this target.
    std::optional<uint64_t> m_runUntilFrame;
    bool m_runUntilTurboAuto = false; // RunUntilFrame turned turbo on, so its end turns it off

    std::function<void()> m_onMachineRan;
    std::function<void()> m_onDebugBreak;
    std::function<void()> m_onEmulatorReset;
};

// Fills the execution-control hooks that the console's ArHost and the MCP server's McpHost
// share, as ui::WireEmulatorHostHooks does for the application. The breakpoint and watchpoint
// hooks that function also wires are the Breakpoints window's and are left unset here, which
// both hosts report as unavailable; the KPrintF rules live in the emulator and are wired.
template <typename Host> void WireMachineHostHooks(Host& host, HeadlessMachine* machine)
{
    host.isRunning = [machine]() { return machine->IsRunning(); };
    host.isPaused = [machine]() { return machine->IsPaused(); };
    host.pause = [machine]() {
        if (machine->IsRunning() && !machine->IsPaused())
            machine->TogglePause();
    };
    host.resume = [machine]() {
        auto* emu = machine->GetEmulator();
        if (emu->HasArmDebug())
            emu->ArmDebugTrace();
        if (machine->IsPaused())
            machine->TogglePause();
    };
    host.stepInto = [machine]() -> bool {
        machine->StepInstruction();
        return true;
    };
    host.stepOver = [machine]() { return machine->StepOver(); };
    host.stepFrame = [machine]() { machine->StepFrame(); };
    host.endFrame = [machine]() { machine->EndFrame(); };
    host.runUntilFrame = [machine](uint64_t targetFrame, bool turbo) {
        return machine->RunUntilFrame(targetFrame, turbo);
    };
    host.getFrameCount = [machine]() -> uint64_t {
        return machine->GetEmulator()->GetTotalFrameCount();
    };
    host.startEmulator = [machine]() { machine->Start(); };
    host.stopEmulator = [machine]() {
        if (machine->IsRunning())
            machine->Stop();
    };

    host.addKprintfBreakpoint = [machine](const std::string& text, core::KprintfMatch match,
                                          bool caseSensitive, bool oneShot) -> int {
        return machine->GetEmulator()->KprintfBreakpoints().Add(text, match, caseSensitive,
                                                                oneShot);
    };
    host.removeKprintfBreakpoint = [machine](int id) {
        return machine->GetEmulator()->KprintfBreakpoints().Remove(id);
    };
    host.clearKprintfBreakpoints = [machine]() {
        machine->GetEmulator()->KprintfBreakpoints().Clear();
    };
    host.listKprintfBreakpoints = [machine]() {
        return machine->GetEmulator()->KprintfBreakpoints().Entries();
    };
}

} // namespace adm::headless
