// Application: the source-level debugger - step/next/finish, breakpoint locations named in
// source terms, print and locals. core/SourceDebugEngine does the work (peekaboo-headless runs
// the same engine); this file connects it to the Source window's context, the console, GDB and
// DAP, and to the toolbar's step buttons.
#include "Application.h"
#include "EmulatorMemoryAccess.h"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>

#include "../ui/views/ARConsoleView.h"
#include "../ui/views/BreakpointsView.h"
#include "../ui/views/DebuggerView.h"
#include "../ui/views/EmulatorView.h"
#include "ArMemoryAccess.h"
#include "CodeLocation.h"
#include "DebugFrame.h"
#include "DebugLines.h"
#include "DebugVariables.h"
#include "Logger.h"
#include "SourceDebugContext.h"
#include "StackUnwinder.h"

namespace adm {
namespace core {

void Application::WireSourceDebug()
{
    SourceDebugEngine::Deps d;
    d.emulator = [this]() -> AmigaEmulator* {
        return m_machine ? &m_machine->Emulator() : nullptr;
    };
    d.run = &m_machine->Run();
    d.breakpoints = Breakpoints();
    d.syncContext = [this]() { SyncSourceDebugContext(); };
    d.context = [this]() -> const SourceDebugContext& {
        return m_debuggerView->GetSourceDebugContext();
    };
    d.programSymbols = [this]() -> const std::vector<ProgramSymbol>& {
        return m_debuggerView->GetProgramSymbols(true);
    };
    d.sourceLine = [this](const std::string& file, uint32_t line) {
        return m_debuggerView->SourceLineText(file, line);
    };
    d.onStepEnded = [this](const SourceStepReport& report, bool stopped, bool unreported) {
        const uint32_t pc = report.result.pc;
        if (unreported) {
            // Nothing has reported this stop: the step ended in a pause of its own.
            m_debuggerView->NotifySourceStep();
            m_gdbServer.NotifyStopped(GdbPacketHandler::StopReason::Trap, pc);
            m_dapServer.NotifyStopped(DapRequestHandler::StopCause::StepEnd, pc);
        } else if (!stopped && m_emulatorView && m_emulatorView->IsRunning() &&
                   m_emulatorView->IsPaused()) {
            // A failed or cancelled step that left the machine halted still owes a DAP client
            // its stop: VS Code keeps the thread "running" until one arrives.
            m_dapServer.NotifyStopped(DapRequestHandler::StopCause::StepEnd, pc);
        }
        if (auto* console = m_debuggerView->GetConsoleView())
            console->AddOutputLine(report.text);
    };
    m_sourceDebug.Init(std::move(d));
}

void Application::SourceStepEmulator(SourceStepKind kind)
{
    std::string error;
    // Step Out without a line table is the CPU-level one: run until the subroutine returns.
    if (kind == SourceStepKind::Out && m_emulatorView && m_emulatorView->IsRunning()) {
        SyncSourceDebugContext();
        if (!HasSourceLines()) {
            if (!m_emulatorView->IsPaused())
                m_emulatorView->TogglePause();
            error = m_emulatorView->StepOut();
            if (error.empty())
                return;
        }
    }
    if (error.empty() && BeginSourceStep(kind, error))
        return;
    if (auto* console = m_debuggerView->GetConsoleView())
        console->AddOutputLine(fmt::format("Cannot {}: {}", SourceStepKindName(kind), error));
}

bool Application::HasSourceLines() const { return m_sourceDebug.HasSourceLines(); }

} // namespace core
} // namespace adm
