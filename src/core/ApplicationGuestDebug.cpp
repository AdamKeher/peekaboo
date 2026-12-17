// ENGINE9000's guest debug registers: the application's side of core::GuestDebugService, which
// peekaboo-headless owns one of too. What differs is only where the service's requests land -
// the Checkpoints window's profile and log, the compiled program's sections, the Breakpoints
// window, the console, and the main window's quit or pause.

#include "Application.h"

#include "../ui/views/ARConsoleView.h"
#include "../ui/views/BreakpointsView.h"
#include "../ui/views/DebuggerView.h"
#include "../ui/views/EmulatorView.h"
#include "LaunchOptions.h"
#include "Logger.h"

namespace adm::core {

void Application::WireGuestDebug()
{
    GuestDebugService::Deps d;
    d.emulator = [this]() -> AmigaEmulator* {
        return m_machine ? &m_machine->Emulator() : nullptr;
    };
    d.checkpoints = &m_debuggerView->GetCheckpointProfile();
    d.frameTiming = &m_debuggerView->GetFrameTimingLog();
    d.where = [this](uint32_t pc) {
        const auto& where = m_debuggerView->GetFrameTimingHooks().where;
        return where ? where(pc) : std::string{};
    };
    d.placeSection = [this](int kind, int ordinal, uint32_t base) {
        return m_compiledProgram.PlaceGuestSection(kind, ordinal, base);
    };
    d.addBreakpoint = [this](uint32_t pc) {
        auto* bps = Breakpoints();
        return bps && bps->AddBreakpointAt(pc, "PC");
    };
    d.say = [this](const std::string& line) {
        if (auto* console = m_debuggerView->GetConsoleView())
            console->AddOutputLine(line);
    };
    d.onExit = [this]() {
        if (GetLaunchOptions().exitOnGuestExit) {
            Logger::Info("Guest debug: quitting (--exit-on-guest-exit)");
            m_wantsToExit = true;
        } else if (m_emulatorView && m_emulatorView->IsRunning()) {
            m_emulatorView->SetPausedState(true);
        }
    };
    m_guestDebug.Init(std::move(d));
}

void Application::ServiceGuestDebug() { m_guestDebug.Service(); }

void Application::ServiceFrameTiming() { m_guestDebug.ServiceFrameTiming(); }

} // namespace adm::core
