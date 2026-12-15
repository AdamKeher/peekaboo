#include "Machine.h"

#include <exception>

#include "EmulatorMemoryAccess.h"
#include "Logger.h"

namespace adm::core {

Machine::Machine()
    : m_emulator(std::make_unique<adm::AmigaEmulator>()), m_run(m_emulator.get()),
      m_breakpoints(&m_run)
{
    try {
        std::filesystem::path emuPath = std::filesystem::canonical("./emulation");
        m_emulator->SetSystemDirectory(emuPath.string());
    } catch (const std::exception& e) {
        Logger::Error("Emulator: Failed to resolve emulation directory: {}", e.what());
    }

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

Machine::~Machine() = default;

bool Machine::EnsureCoreLoaded(std::string& outError)
{
    if (m_emulator->IsCoreLoaded())
        return true;
    const std::string corePath = adm::AmigaEmulator::GetDefaultCorePath();
    // LoadCore only null-checks the libretro entry points; say which build this is rather
    // than crash on a missing adm_* export later.
    if (!adm::AmigaEmulator::VerifyCore(corePath, outError)) {
        Logger::Error("Emulator: {}", outError);
        return false;
    }
    if (!m_emulator->LoadCore(corePath)) {
        outError = "failed to load the bundled PuAE core";
        return false;
    }
    return true;
}

bool Machine::Boot(const BootRequest& request, std::string& outError)
{
    if (!EnsureCoreLoaded(outError))
        return false;

    bool ok = false;
    switch (request.kind) {
        case BootRequest::Kind::Empty:
            ok = m_emulator->StartEmpty();
            break;
        case BootRequest::Kind::Disk:
            ok = m_emulator->LoadADF(request.bytes, request.ext);
            break;
        case BootRequest::Kind::Executable:
            ok = m_emulator->RunExecutable(request.bytes, request.name);
            break;
        case BootRequest::Kind::ConfiguredMounts:
            ok = m_emulator->StartConfiguredHostMounts(outError, request.baseUaeConfig);
            if (!ok && !outError.empty())
                Logger::Error("Emulator: {}", outError);
            break;
    }
    if (!ok)
        return false;

    if (request.freshRunState) {
        m_run.ClearPause();
        m_run.CancelRunUntilFrame();
        m_emulator->SetFrameStopTarget(0);
        m_run.ApplyTurbo();
    }
    NotifyStarted();
    return true;
}

void Machine::Stop()
{
    m_emulator->UnloadCore();
    m_run.ClearPause();
    m_run.CancelRunUntilFrame();
}

bool Machine::Reset()
{
    // Warm boot: frames have to keep running for the injected Ctrl+Amiga+Amiga to be released,
    // hence the unpause before anything else.
    m_run.ClearPause();
    const bool warm = m_emulator->Reset();
    NotifyStarted();
    return warm;
}

// The breakpoint nodes survive a reset but the CPU re-init stops them firing, so they are
// re-armed; DOS breakpoints are keyed to library bases that no longer exist, so they go.
void Machine::NotifyStarted()
{
    m_breakpoints.NotifyEmulatorReset();
    m_dosBreakpoints.Clear();
    if (m_onNewMachine)
        m_onNewMachine();
}

void Machine::BeginHostFrame()
{
    m_run.BeginHostFrame();
    m_breakpoints.Tick();
}

void Machine::SetBreakFilter(BreakStage stage, std::function<bool()> swallow)
{
    (stage == BreakStage::BeforeBuiltin ? m_filterBefore : m_filterAfter) = std::move(swallow);
}

bool Machine::FilterDebugBreak()
{
    if (m_filterBefore && m_filterBefore())
        return true;
    if (BuiltinBreakFilter()) {
        if (m_onBreakSwallowed)
            m_onBreakSwallowed();
        return true;
    }
    return m_filterAfter && m_filterAfter();
}

bool Machine::BuiltinBreakFilter()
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
        m_dosBreakpoints.OnBreak(cpu.pc, DosBreakpoints::CpuRegisterReader(cpu.d, cpu.a),
                                 MakeEmulatorExecReaders(m_emulator.get()));
    if (!decision.ours)
        return false;
    if (decision.resume)
        return true;
    if (m_onDosBreak)
        m_onDosBreak(DosBreakpoints::StopBanner(decision));
    return false;
}

} // namespace adm::core
