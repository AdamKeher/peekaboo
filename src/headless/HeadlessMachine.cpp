#include "HeadlessMachine.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "core/Logger.h"
#include "core/SystemFiles.h"

namespace adm::headless {

namespace {

// EmulatorView's turbo: ten times the machine's own speed is more than the core manages, so the
// frame accumulator is never what holds a turbo run back.
constexpr double kTurboSpeed = 10.0;

} // namespace

HeadlessMachine::HeadlessMachine() : m_emulator(std::make_unique<adm::AmigaEmulator>())
{
    try {
        std::filesystem::path emuPath = std::filesystem::canonical("./emulation");
        m_emulator->SetSystemDirectory(emuPath.string());
    } catch (const std::exception& e) {
        adm::core::Logger::Error("Emulator: Failed to resolve emulation directory: {}", e.what());
    }

    // Nobody is listening. With no device the machine is paced by the wall clock alone, and
    // starting it cannot fail or stall on a sound system that is not there.
    m_emulator->SetAudioDeviceEnabled(false);
    m_emulator->SetMuted(true);
}

bool HeadlessMachine::SelectModel(const std::string& id)
{
    // Ids are spelled "A500" / "A1200OG" in the table; matched without regard to case, so
    // --model a500 does the obvious thing.
    auto upper = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return text;
    };
    for (const auto& info : adm::GetAllAmigaModels()) {
        if (upper(id) != upper(info.id))
            continue;
        // EmulatorView::SetModel: a running machine is restarted as the new one.
        const bool restart = IsRunning();
        m_emulator->ClearUaeConfig();
        const bool configured = m_emulator->SelectModelPreset(info.model);
        if (restart) {
            if (!configured) {
                adm::core::Logger::Warn(
                    "Emulator: in-place configuration power cycle failed; reloading the core");
                Stop();
            }
            if (!Start())
                adm::core::Logger::Error(
                    "Emulator: failed to restart with the selected default model");
        }
        return true;
    }
    return false;
}

bool HeadlessMachine::LoadDocument(const std::string& path, std::string& outError)
{
    const std::filesystem::path file = std::filesystem::u8path(path);
    std::ifstream stream(file, std::ios::binary);
    if (!stream) {
        outError = "cannot open " + path;
        return false;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(stream)),
                              std::istreambuf_iterator<char>());
    if (data.empty()) {
        outError = path + " is empty";
        return false;
    }

    // The extension routes the core's loader (.adf, .adz, .dms, .ipf, .scp ...), as it does for
    // AmigaEmulator::LoadADF everywhere else.
    std::string ext = file.extension().string();
    ext = ext.empty() ? "adf" : ext.substr(1);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    std::error_code ec;
    const auto absolute = std::filesystem::absolute(file, ec);
    m_documentPath = ec ? path : absolute.string();
    m_documentData = std::move(data);
    m_documentExt = std::move(ext);
    return true;
}

bool HeadlessMachine::Start()
{
    if (!m_emulator->IsCoreLoaded()) {
        const std::string corePath = adm::AmigaEmulator::GetDefaultCorePath();
        // LoadCore only null-checks the libretro entry points; say which build this is rather
        // than crash on a missing adm_* export later.
        std::string coreError;
        if (!adm::AmigaEmulator::VerifyCore(corePath, coreError)) {
            adm::core::Logger::Error("Emulator: {}", coreError);
            return false;
        }
        if (!m_emulator->LoadCore(corePath))
            return false;
    }

    // A preset whose Kickstart is not in the ROM folder still boots - on the core's free AROS
    // replacement. The application says so above the picture (MissingKickstartNotice); here
    // the log has to.
    const std::string modelId = adm::GetAmigaModelInfo(m_emulator->GetCurrentModel()).id;
    const auto romDir = std::filesystem::u8path(m_emulator->GetSystemDirectory());
    for (const auto& rom : adm::core::PresetRomNames(modelId)) {
        if (!adm::core::FindPresetRom(romDir, rom, {})) {
            adm::core::Logger::Warn("Emulator: No {} in the ROM folder {}: this {} is running "
                                    "AROS, the free Kickstart.",
                                    rom, romDir.string(), modelId);
            break;
        }
    }

    const bool ok = m_documentData.empty() ? m_emulator->StartEmpty()
                                           : m_emulator->LoadADF(m_documentData, m_documentExt);
    if (ok) {
        m_isPaused = false;
        m_runUntilFrame.reset();
        m_runUntilTurboAuto = false;
        m_emulator->SetFrameStopTarget(0);
        ApplyTurbo();
        if (m_onEmulatorReset)
            m_onEmulatorReset();
    }
    return ok;
}

void HeadlessMachine::Stop()
{
    m_emulator->UnloadCore();
    m_isPaused = false;
    m_runUntilFrame.reset();
    m_runUntilTurboAuto = false;
}

void HeadlessMachine::Reset()
{
    // Warm boot: frames have to keep running for the injected Ctrl+Amiga+Amiga to be released,
    // hence the unpause before anything else.
    m_isPaused = false;
    m_emulator->Reset();
    if (m_onEmulatorReset)
        m_onEmulatorReset();
}

bool HeadlessMachine::IsRunning() const
{
    return m_emulator->IsCoreLoaded() && m_emulator->IsGameLoaded();
}

void HeadlessMachine::TogglePause()
{
    m_isPaused = !m_isPaused;
    if (!m_isPaused && IsRunning()) {
        // Re-arm the breakpoint trace before unpausing: resuming from a breakpoint, the PC is
        // still at its address, and without this the same breakpoint fires again at once.
        if (m_emulator->HasArmDebug())
            m_emulator->ArmDebugTrace();
    }
}

void HeadlessMachine::ToggleTurbo()
{
    if (m_isPaused && IsRunning()) {
        m_isTurbo = !m_isTurbo;
        TogglePause();
    } else {
        m_isTurbo = !m_isTurbo;
    }
    ApplyTurbo();
}

void HeadlessMachine::ApplyTurbo()
{
    m_emulator->SetSpeedMultiplier(m_isTurbo ? kTurboSpeed : 1.0);
}

void HeadlessMachine::MachineRan()
{
    if (m_onMachineRan)
        m_onMachineRan();
}

void HeadlessMachine::StepFrame()
{
    if (m_isPaused && IsRunning()) {
        m_emulator->StepOneFrame();
        FinishSteppedFrame();
        MachineRan();
    }
}

// A stop that is not a real one - a log-mode watchpoint, a DOS breakpoint whose predicate did
// not match - would be carried through to the frame boundary here, as EmulatorView does. Nothing
// sets either in this build, so every pending break is a real stop and the step ends where it
// fired.
void HeadlessMachine::FinishSteppedFrame()
{
    if (m_emulator->IsDebugBreakPending() && m_onDebugBreak)
        m_onDebugBreak();
}

void HeadlessMachine::EndFrame()
{
    // Complete the current frame to the next boundary (stepping past breakpoints) and stay
    // paused, so a mid-frame breakpoint stop becomes a viewable whole frame.
    if (m_isPaused && IsRunning()) {
        m_emulator->RunToFrameEnd();
        MachineRan();
    }
}

bool HeadlessMachine::RunUntilFrame(uint64_t targetFrame, bool turbo)
{
    if (!IsRunning())
        return false;
    const uint64_t cur = m_emulator->GetTotalFrameCount();
    if (targetFrame <= cur)
        return false;

    m_runUntilFrame = targetFrame;
    // Keep the emulator's catch-up batch from running past the target — without this a warp-speed
    // run stops wherever the frame accumulator ran out, tens of frames late.
    m_emulator->SetFrameStopTarget(targetFrame);

    if (turbo && !m_isTurbo) {
        m_isTurbo = true;
        m_runUntilTurboAuto = true;
        ApplyTurbo();
    }

    // Resume execution (mirror TogglePause's un-pause path) so Step() advances frames.
    if (m_isPaused) {
        m_isPaused = false;
        if (m_emulator->HasArmDebug())
            m_emulator->ArmDebugTrace();
    }
    return true;
}

void HeadlessMachine::StepInstruction()
{
    if (m_isPaused && IsRunning()) {
        std::string output;
        m_emulator->ExecuteDebugCommand("t", output);
        m_emulator->ArmDebugTrace();
        m_emulator->RunForStep();
        MachineRan();
    }
}

bool HeadlessMachine::StepOver()
{
    if (!(m_isPaused && IsRunning()))
        return false;

    // Step-over only differs from step-into for subroutine calls (BSR/JSR), which push a return
    // address and come back via RTS. For every other instruction there is nothing to step
    // "over", and 'z' - which runs to the *following* address - would never return.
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

    // 'z' arms a one-shot trace at the return address. The subroutine can span many emulated
    // frames, so resume and let Step() pause when the trace (or a breakpoint in the callee)
    // fires.
    std::string output;
    m_emulator->ExecuteDebugCommand("z", output);
    m_emulator->ArmDebugTrace();
    m_isPaused = false;
    return true;
}

bool HeadlessMachine::Step()
{
    // What EmulatorView::Draw() does every redraw. A machine that was not advanced last turn -
    // paused, stopped - owes no emulated time for the gap; and the per-frame debug harvest is
    // skipped while turbo is actually running the machine.
    if (!m_advancedLastStep)
        m_emulator->ResyncFrameClock();
    m_advancedLastStep = false;
    m_emulator->SetDebugHarvestSuppressed(m_isTurbo && IsRunning() && !m_isPaused);
    // FrameTimeline's arming policy for the core's vpos-0 state capture, which with the MCP
    // server up comes to "always": an agent can call save_state at any moment, and a
    // restorable state only exists at a frame boundary the core has already gone past.
    if (IsRunning())
        m_emulator->SetStateCaptureEnabled(true);

    if (!IsRunning() || m_isPaused)
        return false;

    m_emulator->Update();
    m_advancedLastStep = true;
    MachineRan();
    HandlePostStepStop();
    return true;
}

// After an Update(): pause + notify if a debug break fired or a RunUntilFrame target was
// reached. Any stop cancels a pending run-until-frame and restores turbo if RunUntilFrame
// enabled it.
void HeadlessMachine::HandlePostStepStop()
{
    const bool breakPending = m_emulator->IsDebugBreakPending();
    const bool frameTargetHit =
        m_runUntilFrame && m_emulator->GetTotalFrameCount() >= *m_runUntilFrame;
    if (!breakPending && !frameTargetHit)
        return;

    if (m_runUntilFrame) {
        m_runUntilFrame.reset();
        m_emulator->SetFrameStopTarget(0);
        if (m_runUntilTurboAuto) {
            m_isTurbo = false;
            m_runUntilTurboAuto = false;
            ApplyTurbo();
        }
    }
    m_isPaused = true;
    if (m_onDebugBreak)
        m_onDebugBreak();
}

} // namespace adm::headless
