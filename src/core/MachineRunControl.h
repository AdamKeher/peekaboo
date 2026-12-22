#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "CopperStepReport.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

// The run state of one emulated machine - paused, turbo, a pending run-until-frame target - and
// every operation that starts or stops it: pause and resume, the frame / instruction / step-over
// steps, run-until-frame, and the once-per-host-frame advance with its stop handling.
//
// One implementation for the application's emulator window (ui::EmulatorView) and for
// peekaboo-headless, which began with a hand-kept copy of the window's. core::Machine owns it.
// What the two do differently goes through the hooks: the window releases the mouse when the
// machine pauses, takes it back off the frame timeline before it runs, refuses turbo while a live
// drive is attached, records a GIF frame after each advance and lets log-mode watchpoints and
// unmatched DOS breakpoints keep it running. A hook left empty does nothing.
//
// Nothing here draws or reads input, so it lives in adm_core and needs no GUI library.
class MachineRunControl
{
public:
    // Turbo's speed: ten times the machine's own, more than the core manages, so the frame
    // accumulator is never what holds a turbo run back.
    static constexpr double kTurboSpeed = 10.0;

    explicit MachineRunControl(adm::AmigaEmulator* emulator) : m_emulator(emulator) {}

    adm::AmigaEmulator* Emulator() const { return m_emulator; }

    // A core is loaded and a machine is in it.
    bool IsRunning() const;
    bool IsPaused() const { return m_isPaused; }
    bool IsTurbo() const { return m_isTurbo; }
    // True while the current free run is a transient step-over (run to return), as opposed to a
    // sustained Play. Set by StepOver / ResumeForStep and cleared the moment the machine pauses.
    bool IsStepOverRun() const { return m_runIsStepOver; }
    bool IsRunUntilFramePending() const { return m_runUntilFrame.has_value(); }
    // Whether the last stop was a debug break (as opposed to a run-until-frame target).
    bool LastStopWasBreak() const { return m_lastStopWasBreak; }

    // --- Hooks (all optional) -------------------------------------------------------------
    // The machine is about to run under its own steam: resume, any step, run-until.
    std::function<void()> onWillRun;
    // The machine has just been paused, by any route.
    std::function<void()> onPaused;
    // A debug break fired: true means it is not worth surfacing and the machine keeps running
    // (a log-mode watchpoint that recorded its hit, a DOS breakpoint whose predicate did not
    // match). Consulted before the machine pauses.
    std::function<bool()> debugBreakFilter;
    // The machine stopped by itself: a breakpoint, or a run-until-frame target.
    std::function<void()> onDebugBreak;
    // Asked before turbo is turned on; false refuses it.
    std::function<bool()> canEnterTurbo;
    // The host's own mute, kept while turbo mutes the machine and restored after it.
    std::function<bool()> isUserMuted;
    // After every batch of frames Step() ran.
    std::function<void()> onAdvanced;
    // After any run of the core - Step(), a frame step, an instruction step, EndFrame() - with
    // that run's debug data still in the emulator.
    std::function<void()> onMachineRan;
    // The frame timeline is playing recorded frames into the paused machine as one unbroken
    // stream (core::FrameTimeline::IsPlayingContinuously). A host frame that Step() did not
    // advance is then not a stop.
    std::function<bool()> isTimelinePlaying;

    // --- Pause and turbo -------------------------------------------------------------------
    void TogglePause();
    // Forces the paused state (restoring a session, a debugger that stops the machine itself).
    void SetPaused(bool paused);
    // A new machine starts unpaused: clears the flag and nothing else.
    void ClearPause() { m_isPaused = false; }
    void ToggleTurbo();
    // Sets turbo without touching the pause state (the toolbar check box).
    void SetTurbo(bool on);
    // Re-applies the speed and the mute for the current turbo state.
    void ApplyTurbo();

    // --- Steps (each needs a running, paused machine) ---------------------------------------
    void StepFrame();
    void EndFrame();
    void StepInstruction();
    // A step for a person or an agent. On a CPU parked in STOP a trace step executes nothing
    // (it burns a few colour clocks and stops again at the same PC), so this one runs until an
    // interrupt wakes the CPU and stops on the handler's first instruction - asynchronously,
    // as a step over a call does: true when it did that (the stop is reported on the debug
    // break), false for an ordinary single-instruction step. The GDB stub and the source
    // stepper keep StepInstruction: they expect every step to stop before returning.
    bool StepInstructionOrWake();
    // Whether the CPU is parked in STOP, waiting for an interrupt.
    bool IsCpuStopped() const;
    // Presses the freezer cartridge's button. The cartridge takes the machine over at the next
    // instruction the CPU runs, so a paused machine is resumed. True with the cartridge's name in
    // `message`; false with the reason.
    bool FreezeCartridge(std::string& message);
    // True when the machine was resumed to run a subroutine call to its return (the stop is
    // reported later, on the debug break); false when it was a single instruction step.
    bool StepOver();
    // Step out: runs until the subroutine the CPU is in returns, and stops at the caller's next
    // instruction (core 1.119.0's "fu" trace: the first return instruction that executes with A7
    // at or above today's, in the same supervisor state). Callees and interrupt handlers return
    // below that A7 or on the other stack, so they do not end it. Like a step over of a call it
    // runs asynchronously and is reported on the debug break. Empty on success, else why not.
    std::string StepOut();
    // Runs until the PC leaves Kickstart ROM ($F80000-$FFFFFF), for a stop that landed inside
    // the OS: the first instruction outside it, whether a return or an interrupt handler in RAM.
    std::string StepOutOfRom();
    // A debugger-driven run that ends at a trace the caller has just set: resumes like Play but
    // counts as a step-over run, and PauseForStep stops it again without reporting a break.
    bool ResumeForStep();
    void PauseForStep();
    // Runs until the emulated frame counter reaches targetFrame, then pauses and reports it like
    // a breakpoint stop. With turbo, warp is on for the run and turned off again at its end.
    // False if the machine is not running or the target is not ahead.
    bool RunUntilFrame(uint64_t targetFrame, bool turbo);
    // Drops a pending run-until target, and the turbo it turned on.
    void CancelRunUntilFrame();
    // Arms the core's one-shot debug trace, when the core has it: the instruction the machine
    // stopped on is stepped over instead of hitting its breakpoint again.
    void ArmTraceIfAble();
    // Copper single-step: runs until the Copper completes its next instruction, where the core
    // stops the machine and holds the Copper. A Copper that never executes (its DMA off, or
    // stopped for the frame) would leave this running forever, so it gives up after
    // kCopperStepMaxFrames frames, pauses, and ConsumeCopperStepGaveUp() says so once.
    // False if the machine is not running and paused, or the core has no Copper step.
    static constexpr uint64_t kCopperStepMaxFrames = 3;
    bool StepCopper();
    bool IsCopperStepPending() const { return m_copperStepDeadline.has_value(); }
    // The last step that completed or gave up; seq 0 when there has been none.
    const CopperStepReport& LastCopperStep() const { return m_lastCopperStep; }

    // --- The host's frame -------------------------------------------------------------------
    // At the start of every host frame, before Step(): a machine that was not advanced in the
    // last one owes no emulated time for the gap, and the per-frame debug harvest is skipped
    // while turbo is running the machine.
    void BeginHostFrame();
    // Advances a running, unpaused machine by one host frame's worth of emulated frames, then
    // pauses it if a debug break fired or a run-until target was reached. True if it ran.
    bool Step();

private:
    void FinishSteppedFrame();
    void HandlePostStepStop();
    void NotifyWillRun();
    void NotifyPaused();
    void NotifyMachineRan();

    adm::AmigaEmulator* m_emulator;

    bool m_isPaused = false;
    bool m_isTurbo = false;
    bool m_runIsStepOver = false;
    bool m_lastStopWasBreak = false;
    std::optional<uint64_t> m_runUntilFrame;
    std::optional<uint64_t> m_copperStepDeadline; // frame by which a Copper step gives up
    CopperStepReport m_lastCopperStep;
    bool m_runUntilTurboAuto = false; // RunUntilFrame turned turbo on, so its end turns it off
    // Whether the last host frame advanced the machine. One that did not (paused, hidden)
    // restarts the emulator's frame clock, so resuming does not run the gap as catch-up.
    bool m_advancedLastFrame = false;
    bool m_advancedThisFrame = false;
};

// Fills the execution-control hooks that the console's core::ArHost and the MCP server's
// core::McpHost share - the two are unrelated structs that happen to use the same field names, so
// this is templated on the host. stepInto gets a bool-returning lambda: std::function<bool()>
// takes it, and std::function<void()> accepts it too, discarding the result.
template <typename Host> void WireRunControlHostHooks(Host& host, MachineRunControl* run)
{
    host.isRunning = [run]() { return run && run->IsRunning(); };
    host.isPaused = [run]() { return run && run->IsPaused(); };
    host.pause = [run]() {
        if (run && run->IsRunning() && !run->IsPaused())
            run->TogglePause();
    };
    // Arms the trace even on a machine that is already running, as the console's "g" always
    // has: whatever it stopped on is stepped over rather than firing again.
    host.resume = [run]() {
        if (!run)
            return;
        run->ArmTraceIfAble();
        if (run->IsPaused())
            run->TogglePause();
    };
    host.stepInto = [run]() -> bool {
        if (!run)
            return false;
        run->StepInstructionOrWake();
        return true;
    };
    host.stepOver = [run]() { return run && run->StepOver(); };
    host.stepOut = [run]() -> std::string { return run ? run->StepOut() : "no machine"; };
    host.stepOutOfRom = [run]() -> std::string { return run ? run->StepOutOfRom() : "no machine"; };
    host.stepCopper = [run]() { return run && run->StepCopper(); };
    host.lastCopperStep = [run]() { return run ? run->LastCopperStep() : CopperStepReport{}; };
    host.runUntilFrame = [run](uint64_t targetFrame, bool turbo) {
        return run && run->RunUntilFrame(targetFrame, turbo);
    };
    // Only McpHost has this one (run_until's timeout).
    if constexpr (requires { host.cancelRunUntilFrame; })
        host.cancelRunUntilFrame = [run]() {
            if (run)
                run->CancelRunUntilFrame();
        };
    host.freezeCartridge = [run](std::string& message) {
        if (run)
            return run->FreezeCartridge(message);
        message = "no machine";
        return false;
    };
}

} // namespace adm::core
