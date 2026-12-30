#include "MachineRunControl.h"

#include <string>

#include <fmt/format.h>

#include "AmigaEmulator.h"
#include "McpAgentTools.h"

namespace adm::core {

bool MachineRunControl::IsRunning() const
{
    return m_emulator && m_emulator->IsCoreLoaded() && m_emulator->IsGameLoaded();
}

void MachineRunControl::NotifyWillRun()
{
    if (onWillRun)
        onWillRun();
}

void MachineRunControl::NotifyPaused()
{
    // Paused by any other route while a Copper step was still waiting: disarm it, or the next
    // run would stop on a Copper instruction nobody asked for.
    if (m_copperStepDeadline) {
        m_copperStepDeadline.reset();
        if (m_emulator && IsRunning())
            m_emulator->ArmCopperStep(false);
    }
    if (onPaused)
        onPaused();
}

bool MachineRunControl::StepCopper()
{
    if (!(m_isPaused && IsRunning()) || !m_emulator->HasCopperStep())
        return false;
    NotifyWillRun();
    m_emulator->ArmCopperStep(true);
    m_copperStepDeadline = m_emulator->GetTotalFrameCount() + kCopperStepMaxFrames;
    // Step over a breakpoint the CPU is sitting on, as any resume does.
    m_emulator->ArmDebugTrace();
    m_runIsStepOver = true; // a transient run, like step-over's run to return
    m_isPaused = false;
    return true;
}

void MachineRunControl::NotifyMachineRan()
{
    if (onMachineRan)
        onMachineRan();
}

void MachineRunControl::ArmTraceIfAble()
{
    if (m_emulator && m_emulator->HasArmDebug())
        m_emulator->ArmDebugTrace();
}

void MachineRunControl::TogglePause()
{
    if (m_isPaused)
        NotifyWillRun(); // about to resume
    m_isPaused = !m_isPaused;
    if (m_isPaused) {
        NotifyPaused();
    } else if (IsRunning()) {
        m_runIsStepOver = false; // a manual Play / continue is a sustained run
        // Re-arm the breakpoint trace before unpausing. Resuming from a breakpoint, the PC is
        // still AT the breakpoint's address (the debugger stops before the instruction runs), so
        // without this the same breakpoint fires again at once - the machine advances one
        // instruction and breaks (the "stutter"). ArmDebugTrace() makes the core step over that
        // first instruction. A no-op when no breakpoint or trace is active. This covers every
        // resume path - toolbar, F5, menu, MCP; the console's "g" arms separately.
        ArmTraceIfAble();
    }
}

void MachineRunControl::SetPaused(bool paused)
{
    if (m_isPaused == paused)
        return;
    if (!paused)
        NotifyWillRun();
    m_isPaused = paused;
    if (m_isPaused)
        NotifyPaused();
}

void MachineRunControl::ToggleTurbo()
{
    if (!m_isTurbo && canEnterTurbo && !canEnterTurbo())
        return;
    if (m_isPaused && IsRunning()) {
        m_isTurbo = !m_isTurbo;
        TogglePause();
    } else {
        m_isTurbo = !m_isTurbo;
    }
    ApplyTurbo();
}

void MachineRunControl::SetTurbo(bool on)
{
    if (on && !m_isTurbo && canEnterTurbo && !canEnterTurbo())
        return;
    m_isTurbo = on;
    if (IsRunning())
        ApplyTurbo();
}

void MachineRunControl::ApplyTurbo()
{
    if (!m_emulator)
        return;
    m_emulator->SetSpeedMultiplier(m_isTurbo ? kTurboSpeed : 1.0);
    m_emulator->SetMuted(m_isTurbo || (isUserMuted && isUserMuted()));
}

void MachineRunControl::StepFrame()
{
    if (m_isPaused && IsRunning()) {
        NotifyWillRun();
        m_emulator->StepOneFrame();
        FinishSteppedFrame();
        NotifyMachineRan();
    }
}

// A log-mode watchpoint (or a DOS breakpoint whose name predicate did not match) stops
// retro_run() part-way through the frame. The running path pumps those through
// HandlePostStepStop(), which records the hit and lets the machine continue; a manual frame step
// had no such pump, so the hits were dropped on the floor and the "frame" was really a truncated
// fragment ending at the first access. Drain the filtered breaks here and carry the frame through
// to its boundary. A genuine breakpoint still stops the step where it fired.
void MachineRunControl::FinishSteppedFrame()
{
    constexpr int kMaxIters = 600; // a PAL frame is ~313 lines; this comfortably clears one
    for (int i = 0; i < kMaxIters; ++i) {
        if (!m_emulator->IsDebugBreakPending())
            return; // the step completed cleanly
        if (!debugBreakFilter || !debugBreakFilter()) {
            // A real stop. Surface it the same way the running path does.
            m_lastStopWasBreak = true;
            if (onDebugBreak)
                onDebugBreak();
            return;
        }
        // Re-arm the trace exactly as a manual resume does, so the instruction we stopped on is
        // stepped over rather than re-firing forever.
        ArmTraceIfAble();
        if (!m_emulator->IsPartialFrame())
            return; // the break landed on the frame boundary - the frame is already complete
        m_emulator->RunForStep(); // finish the interrupted frame
    }
}

void MachineRunControl::EndFrame()
{
    // Complete the current frame to the next boundary (stepping past breakpoints) and stay
    // paused, so a mid-frame breakpoint stop becomes a viewable whole frame.
    if (m_isPaused && IsRunning()) {
        NotifyWillRun();
        m_emulator->RunToFrameEnd();
        NotifyMachineRan();
    }
}

bool MachineRunControl::RunUntilFrame(uint64_t targetFrame, bool turbo)
{
    if (!IsRunning())
        return false;
    const uint64_t cur = m_emulator->GetTotalFrameCount();
    if (targetFrame <= cur)
        return false;

    NotifyWillRun();
    m_runUntilFrame = targetFrame;
    // Keep the emulator's catch-up batch from running past the target - without this a warp-speed
    // run stops wherever the frame accumulator ran out, tens of frames late.
    m_emulator->SetFrameStopTarget(targetFrame);

    if (turbo && !m_isTurbo) {
        m_isTurbo = true;
        m_runUntilTurboAuto = true;
        ApplyTurbo();
    }

    // Resume execution (TogglePause's un-pause path) so Step() advances frames.
    if (m_isPaused) {
        m_isPaused = false;
        m_runIsStepOver = false;
        ArmTraceIfAble();
    }
    return true;
}

void MachineRunControl::CancelRunUntilFrame()
{
    if (!m_runUntilFrame)
        return;
    m_runUntilFrame.reset();
    if (m_emulator)
        m_emulator->SetFrameStopTarget(0);
    if (m_runUntilTurboAuto) {
        m_isTurbo = false;
        m_runUntilTurboAuto = false;
        ApplyTurbo();
    }
}

void MachineRunControl::StepInstruction()
{
    if (m_isPaused && IsRunning()) {
        NotifyWillRun();
        std::string output;
        m_emulator->ExecuteDebugCommand("t", output);
        m_emulator->ArmDebugTrace();
        m_emulator->RunForStep();
        NotifyMachineRan();
    }
}

bool MachineRunControl::IsCpuStopped() const
{
    core::CpuExtendedState ext;
    return m_emulator && m_emulator->HasCpuExtState() && m_emulator->GetCpuExtState(ext) &&
           ext.stopped;
}

bool MachineRunControl::FreezeCartridge(std::string& message)
{
    if (!m_emulator || !IsRunning()) {
        message = "no machine is running";
        return false;
    }
    if (!m_emulator->FreezeCartridge(&message))
        return false;
    message = m_emulator->GetCartridgeName();
    if (m_isPaused)
        TogglePause();
    return true;
}

bool MachineRunControl::StepInstructionOrWake()
{
    if (!(m_isPaused && IsRunning()))
        return false;
    adm::AmigaEmulator::CpuState st{};
    if (!IsCpuStopped() || !CoreVersionAtLeast(m_emulator->GetCoreVersion(), 1, 118) ||
        !m_emulator->GetCpuState(st)) {
        StepInstruction();
        return false;
    }
    // 1540's "fx": run until the first instruction outside the STOP itself. Nothing executes
    // until an interrupt (or a reset) ends the STOP, and the first instruction after that is
    // the handler's - the stop lands before it runs.
    NotifyWillRun();
    std::string output;
    if (!m_emulator->ExecuteDebugCommand(fmt::format("fx {:x} {:x}", st.pc, st.pc + 4), output)) {
        StepInstruction();
        return false;
    }
    m_emulator->ArmDebugTrace();
    m_runIsStepOver = true; // a transient run to the wake-up, like a step over of a call
    m_isPaused = false;
    return true;
}

bool MachineRunControl::StepOver()
{
    if (!(m_isPaused && IsRunning()))
        return false;
    NotifyWillRun();

    // Step-over only differs from step-into for subroutine calls (BSR/JSR), which push a return
    // address and come back via RTS. For every other instruction (including RTS/JMP/taken
    // branches) there is nothing to step "over", and 'z' - which runs to the *following* address
    // - would never return. So only calls get the run-to-return treatment.
    bool isCall = false;
    adm::AmigaEmulator::CpuState st;
    char mnemo[128] = {0};
    char hex[64] = {0};
    uint32_t nextPc = 0;
    if (m_emulator->GetCpuState(st) &&
        m_emulator->Disassemble(st.pc, mnemo, sizeof(mnemo), hex, sizeof(hex), nextPc)) {
        std::string m(mnemo);
        size_t s = m.find_first_not_of(' ');
        if (s != std::string::npos)
            m = m.substr(s);
        isCall = (m.rfind("BSR", 0) == 0 || m.rfind("JSR", 0) == 0);
    }

    if (!isCall) {
        StepInstruction();
        return false;
    }

    // 'z' arms a one-shot trace (TRACE_MATCH_PC) at the return address. A called subroutine can
    // span many emulated frames (e.g. a disk read), so a single frame cannot be run here - resume
    // and let Step() pause when the trace (or any breakpoint inside the callee) fires.
    std::string output;
    m_emulator->ExecuteDebugCommand("z", output);
    m_emulator->ArmDebugTrace();
    m_runIsStepOver = true; // transient run-to-return, not a sustained Play
    m_isPaused = false;
    return true;
}

std::string MachineRunControl::StepOut()
{
    if (!IsRunning())
        return "the emulator is not running";
    if (!m_isPaused)
        return "pause the machine first";
    if (!CoreVersionAtLeast(m_emulator->GetCoreVersion(), 1, 119))
        return "step out needs core 1.119.0 or later";
    adm::AmigaEmulator::CpuState st{};
    if (!m_emulator->GetCpuState(st))
        return "the CPU state is unavailable";
    // A7 is the stack in use, the supervisor stack in supervisor mode: a return that pops this
    // frame runs at this A7 or above, and in the same mode.
    const bool supervisor = (st.sr & 0x2000) != 0;
    NotifyWillRun();
    std::string output;
    if (!m_emulator->ExecuteDebugCommand(fmt::format("fu {:x} {}", st.a[7], supervisor ? 1 : 0),
                                         output))
        return "the step could not be armed";
    m_emulator->ArmDebugTrace();
    m_runIsStepOver = true; // a transient run to the return, like a step over of a call
    m_isPaused = false;
    return {};
}

std::string MachineRunControl::StepOutOfRom()
{
    if (!IsRunning())
        return "the emulator is not running";
    if (!m_isPaused)
        return "pause the machine first";
    if (!CoreVersionAtLeast(m_emulator->GetCoreVersion(), 1, 118))
        return "running out of ROM needs core 1.118.0 or later";
    adm::AmigaEmulator::CpuState st{};
    if (!m_emulator->GetCpuState(st))
        return "the CPU state is unavailable";
    constexpr uint32_t kRomStart = 0xF80000, kRomEnd = 0x1000000;
    if (st.pc < kRomStart || st.pc >= kRomEnd)
        return fmt::format("the PC (${:08X}) is not in Kickstart ROM ($F80000-$FFFFFF)", st.pc);
    NotifyWillRun();
    std::string output;
    // 1540's "fx": run until the PC leaves [start, end).
    if (!m_emulator->ExecuteDebugCommand(fmt::format("fx {:x} {:x}", kRomStart, kRomEnd), output))
        return "the run could not be armed";
    m_emulator->ArmDebugTrace();
    m_runIsStepOver = true;
    m_isPaused = false;
    return {};
}

bool MachineRunControl::ResumeForStep()
{
    if (!IsRunning())
        return false;
    if (m_isPaused) {
        NotifyWillRun();
        m_isPaused = false;
    }
    m_runIsStepOver = true;
    m_emulator->ArmDebugTrace();
    return true;
}

void MachineRunControl::PauseForStep()
{
    if (!IsRunning())
        return;
    m_isPaused = true;
    m_runIsStepOver = false;
}

void MachineRunControl::BeginHostFrame()
{
    m_advancedLastFrame = m_advancedThisFrame;
    m_advancedThisFrame = false;
    if (!m_emulator)
        return;
    // Timeline playback advances the paused machine itself, a frame at a time, and its sound is
    // one stream. Ending that stream here queued a fade to silence behind every replayed frame:
    // the sound card dipped to nothing fifty times a second, and the extra audio was then cut
    // from the front of the frames after it.
    if (!m_advancedLastFrame && !(isTimelinePlaying && isTimelinePlaying()))
        m_emulator->ResyncFrameClock();
    // Synced every host frame regardless of what is drawn, so the core-side harvest tracks the
    // turbo / pause state immediately.
    m_emulator->SetDebugHarvestSuppressed(m_isTurbo && IsRunning() && !m_isPaused);
}

bool MachineRunControl::Step()
{
    if (!IsRunning() || m_isPaused)
        return false;

    m_emulator->Update();
    m_advancedThisFrame = true;
    if (onAdvanced)
        onAdvanced();
    NotifyMachineRan();
    HandlePostStepStop();
    return true;
}

// After an Update(): pause and notify if a debug break fired or a RunUntilFrame target was
// reached. Any stop cancels a pending run-until-frame, and the turbo it turned on.
void MachineRunControl::HandlePostStepStop()
{
    bool breakPending = m_emulator->IsDebugBreakPending();
    // A Copper step that landed on this break owns it, even if a log-mode watchpoint fired on
    // the same one (the filter still runs, so that hit is still logged).
    const bool copperStepLanded = m_copperStepDeadline && m_emulator->IsCopperHeld();
    // A log-mode watchpoint records its hit and keeps running: breaking on every access would
    // make a wide read watchpoint unusable. Re-arm the trace exactly as a manual resume does, so
    // the machine continues cleanly instead of stuttering on the break.
    if (breakPending && debugBreakFilter && debugBreakFilter() && !copperStepLanded) {
        breakPending = false;
        ArmTraceIfAble();
    }
    const bool frameTargetHit =
        m_runUntilFrame && m_emulator->GetTotalFrameCount() >= *m_runUntilFrame;
    const bool copperStepExpired = !breakPending && m_copperStepDeadline &&
                                   m_emulator->GetTotalFrameCount() >= *m_copperStepDeadline;
    if (!breakPending && !frameTargetHit && !copperStepExpired)
        return;

    // Settle a Copper step before NotifyPaused() disarms it: either the core says the Copper
    // completed an instruction, or the step ran out of frames.
    if (m_copperStepDeadline) {
        adm::AmigaEmulator::CopperStepHit hit;
        if (m_emulator->ConsumeCopperStepHit(hit)) {
            m_lastCopperStep = {
                m_lastCopperStep.seq + 1, false, hit.ip, hit.ir0, hit.ir1, hit.vpos, hit.hpos};
        } else if (copperStepExpired) {
            const uint64_t seq = m_lastCopperStep.seq + 1;
            m_lastCopperStep = CopperStepReport{};
            m_lastCopperStep.seq = seq;
            m_lastCopperStep.gaveUp = true;
        }
    }

    CancelRunUntilFrame();
    m_isPaused = true;
    m_runIsStepOver = false; // the transient step-over run (if any) has ended
    NotifyPaused();
    m_lastStopWasBreak = breakPending;
    if (onDebugBreak)
        onDebugBreak();
}

} // namespace adm::core
