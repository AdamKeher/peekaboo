#include "HeadlessMachine.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "core/EmulatorMemoryAccess.h"
#include "core/Logger.h"
#include "core/SystemFiles.h"

namespace adm::headless {

HeadlessMachine::HeadlessMachine()
    : m_emulator(std::make_unique<adm::AmigaEmulator>()), m_run(m_emulator.get()),
      m_breakpoints(&m_run)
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

    // The application's emulator window wires the same run control to its windows; here it is
    // wired to the breakpoints and to whoever drives this machine.
    m_run.isUserMuted = []() { return true; }; // turbo ending must not unmute it
    m_run.debugBreakFilter = [this]() { return FilterDebugBreak(); };
    m_run.onDebugBreak = [this]() {
        // First, so the hit is counted (and a one-shot gone) before anything reports the stop.
        m_breakpoints.OnDebugBreak();
        if (m_onDebugBreak)
            m_onDebugBreak();
    };
    m_run.onMachineRan = [this]() {
        if (m_onMachineRan)
            m_onMachineRan();
    };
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
        m_run.ClearPause();
        m_run.CancelRunUntilFrame();
        m_emulator->SetFrameStopTarget(0);
        m_run.ApplyTurbo();
        NotifyEmulatorReset();
    }
    return ok;
}

void HeadlessMachine::Stop()
{
    m_emulator->UnloadCore();
    m_run.ClearPause();
    m_run.CancelRunUntilFrame();
}

void HeadlessMachine::Reset()
{
    // Warm boot: frames have to keep running for the injected Ctrl+Amiga+Amiga to be released,
    // hence the unpause before anything else.
    m_run.ClearPause();
    m_emulator->Reset();
    NotifyEmulatorReset();
}

// What Application does on a new machine: the breakpoint nodes survive a reset but the CPU
// re-init stops them firing, so they are re-armed; DOS breakpoints are keyed to library bases
// that no longer exist, so they go.
void HeadlessMachine::NotifyEmulatorReset()
{
    m_breakpoints.NotifyEmulatorReset();
    m_dosBreakpoints.Clear();
    if (m_onEmulatorReset)
        m_onEmulatorReset();
}

bool HeadlessMachine::Step()
{
    // What EmulatorView::Draw() does every redraw, before it steps the machine.
    m_run.BeginHostFrame();
    // FrameTimeline's arming policy for the core's vpos-0 state capture, which with the MCP
    // server up comes to "always": an agent can call save_state at any moment, and a
    // restorable state only exists at a frame boundary the core has already gone past.
    if (IsRunning())
        m_emulator->SetStateCaptureEnabled(true);

    // The Breakpoints window's per-frame upkeep, which the application runs open or not.
    m_breakpoints.Tick();

    return m_run.Step();
}

bool HeadlessMachine::FilterDebugBreak()
{
    if (m_breakpoints.ConsumeLogModeBreak() || m_breakpoints.ConsumeIgnoredWatchBreak())
        return true;

    // A DOS breakpoint whose predicate did not match the call resumes; one that did is a real
    // stop, reported with what the call carried.
    if (m_dosBreakpoints.Empty())
        return false;
    adm::AmigaEmulator::CpuState cpu{};
    if (!m_emulator->GetCpuState(cpu))
        return false;
    const auto decision =
        m_dosBreakpoints.OnBreak(cpu.pc, core::DosBreakpoints::CpuRegisterReader(cpu.d, cpu.a),
                                 core::MakeEmulatorExecReaders(m_emulator.get()));
    if (!decision.ours)
        return false;
    if (decision.resume)
        return true;
    if (m_onDosBreak)
        m_onDosBreak(core::DosBreakpoints::StopBanner(decision));
    return false;
}

} // namespace adm::headless
