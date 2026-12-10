// Application: the source-level debugger - step/next/finish, breakpoint locations named in
// source terms, print and locals. The pieces are core/SourceStepper (the state machine),
// core/DebugVariables (DWARF variables) and core/CodeLocation; this file connects them to the
// running machine, the break pipeline, the console and the MCP tools.
#include "Application.h"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>

#include "../ui/views/ARConsoleView.h"
#include "../ui/views/BreakpointsView.h"
#include "../ui/views/DebuggerView.h"
#include "../ui/views/EmulatorHostHooks.h"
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

namespace {

// How long one frame may spend single-stepping a source line before handing the frame back to
// the UI. The rest of the line is stepped on the next frame.
constexpr auto kStepBudgetPerFrame = std::chrono::milliseconds(8);

bool IsCallMnemonic(const char* mnemo)
{
    std::string m(mnemo);
    const size_t s = m.find_first_not_of(' ');
    if (s == std::string::npos)
        return false;
    m = m.substr(s);
    return m.rfind("BSR", 0) == 0 || m.rfind("JSR", 0) == 0;
}

std::string FileName(const std::string& path)
{
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

} // namespace

SourceStepMachine Application::MakeSourceStepMachine()
{
    SourceStepMachine m;
    auto* view = m_emulatorView.get();
    auto cpu = [view]() {
        AmigaEmulator::CpuState st{};
        if (view)
            view->GetCpuState(st);
        return st;
    };
    m.pc = [cpu]() { return cpu().pc; };
    m.sp = [cpu]() { return cpu().a[7]; };
    m.supervisor = [cpu]() { return (cpu().sr & 0x2000) != 0; };
    m.readLong = [view](uint32_t addr, uint32_t& out) {
        ArMemoryAccess mem;
        ui::BuildEmulatorMemoryAccess(mem, view ? view->GetEmulator() : nullptr);
        bool ok = false;
        out = mem.ReadLong(addr, &ok);
        return ok;
    };

    // A breakpoint the user set, at the address a single step lands on: GDB stops there, and
    // the core never would (a step resumes past the breakpoint at the pc it starts from).
    std::vector<uint32_t> userBreaks;
    if (auto* bps = m_debuggerView->GetBreakpointsView()) {
        for (const auto& b : bps->ListPcBreakpoints())
            if (b.enabled && !b.condEnabled)
                userBreaks.push_back(b.addr);
    }

    m.stepInstruction = [view]() {
        if (!view || !view->IsRunning() || !view->IsPaused())
            return false;
        view->StepInstruction();
        // Every step ends in a debug stop; take it, which also latches a watchpoint hit.
        if (auto* emu = view->GetEmulator())
            emu->IsDebugBreakPending();
        return true;
    };
    m.stoppedByBreakpoint = [this, view, userBreaks, cpu]() {
        auto* emu = view ? view->GetEmulator() : nullptr;
        if (!emu)
            return false;
        AmigaEmulator::MemwatchHit hit;
        if (emu->GetLastMemwatchHit(hit)) {
            // The same judgement the break filter makes: a watchpoint told to ignore this
            // address, or one that only logs, does not stop anything.
            auto* bps = m_debuggerView->GetBreakpointsView();
            if (bps && (bps->ConsumeLogModeBreak() || bps->ConsumeIgnoredWatchBreak()))
                return false;
            return true;
        }
        const uint32_t pc = cpu().pc;
        return std::find(userBreaks.begin(), userBreaks.end(), pc) != userBreaks.end();
    };
    m.runTo = [view](uint32_t addr) {
        auto* emu = view ? view->GetEmulator() : nullptr;
        if (!emu)
            return false;
        // UAE's PC-range trace: stops when start <= pc < end.
        std::string out;
        if (!emu->ExecuteDebugCommand(fmt::format("f {:x} {:x}", addr, addr + 1), out))
            return false;
        return view->ResumeForStep();
    };
    m.runToReturn = [view]() {
        auto* emu = view ? view->GetEmulator() : nullptr;
        if (!emu)
            return false;
        // Stops at RTS, RTE or RTR.
        std::string out;
        if (!emu->ExecuteDebugCommand("fi", out))
            return false;
        return view->ResumeForStep();
    };
    m.callReturn = [view](uint32_t pc) -> std::optional<uint32_t> {
        auto* emu = view ? view->GetEmulator() : nullptr;
        char mnemo[128] = {0};
        char hex[64] = {0};
        uint32_t next = 0;
        if (emu && emu->Disassemble(pc, mnemo, sizeof(mnemo), hex, sizeof(hex), next) &&
            IsCallMnemonic(mnemo))
            return next;
        return std::nullopt;
    };
    // The opcode word, through the core's own reader: code runs from places the host's memory
    // regions do not cover (UAE's boot ROM at $F00000, for one).
    auto opcodeAt = [view](uint32_t pc) -> std::optional<uint16_t> {
        auto* emu = view ? view->GetEmulator() : nullptr;
        char mnemo[128] = {0};
        char hex[64] = {0};
        uint32_t next = 0;
        if (!emu || !emu->Disassemble(pc, mnemo, sizeof(mnemo), hex, sizeof(hex), next))
            return std::nullopt;
        unsigned value = 0;
        if (std::sscanf(hex, "%4x", &value) != 1)
            return std::nullopt;
        return static_cast<uint16_t>(value);
    };
    m.isReturn = [opcodeAt](uint32_t pc) {
        const auto op = opcodeAt(pc);
        return op && (*op == 0x4e75 || *op == 0x4e74 || *op == 0x4e77); // RTS, RTD, RTR
    };
    m.isExceptionReturn = [opcodeAt](uint32_t pc) {
        const auto op = opcodeAt(pc);
        return op && *op == 0x4e73;
    };
    ui::DebuggerView* dbg = m_debuggerView.get();
    m.lineAt = [dbg](uint32_t pc) -> std::optional<SourcePosition> {
        const SourceDebugContext& ctx = dbg->GetSourceDebugContext();
        if (!ctx.lines)
            return std::nullopt;
        const auto link = ctx.ToLink(pc);
        if (!link)
            return std::nullopt;
        const auto row = ctx.lines->RowAt(*link);
        if (!row)
            return std::nullopt;
        SourcePosition p;
        p.file = row->file;
        p.fileId = row->fileId;
        p.line = row->line;
        p.stmtStart = row->stmtStart;
        return p;
    };
    // This function's return address and frame, from its own call-frame information. The
    // caller needs none: `main`'s caller is the startup code, which has no CFI. An inlined
    // function has no frame of its own, so this finishes the function it was inlined into.
    m.callerFrame = [dbg, cpu,
                     read = m.readLong]() -> std::optional<std::pair<uint32_t, uint32_t>> {
        const SourceDebugContext& ctx = dbg->GetSourceDebugContext();
        if (!ctx.frames)
            return std::nullopt;
        const AmigaEmulator::CpuState st = cpu();
        const auto link = ctx.ToLink(st.pc);
        CfiRow row;
        if (!link || !ctx.frames->ResolveRow(*link, row) || !row.cfaValid || row.cfaReg >= 16)
            return std::nullopt;
        const uint32_t reg = row.cfaReg < 8 ? st.d[row.cfaReg] : st.a[row.cfaReg - 8];
        const uint32_t cfa = reg + static_cast<uint32_t>(row.cfaOffset);
        const CfiRegRule& ra = row.reg[std::min<uint32_t>(row.raRegister, kCfiRegCount - 1)];
        if (ra.kind != CfiRegRuleKind::OffsetCfa)
            return std::nullopt;
        uint32_t ret = 0;
        if (!read(cfa + static_cast<uint32_t>(ra.offset), ret) || ret == 0 || (ret & 1) != 0)
            return std::nullopt;
        return std::make_pair(ret, cfa);
    };
    return m;
}

void Application::SourceStepEmulator(SourceStepKind kind)
{
    std::string error;
    if (BeginSourceStep(kind, error))
        return;
    if (auto* console = m_debuggerView->GetConsoleView())
        console->AddOutputLine(fmt::format("Cannot {}: {}", SourceStepKindName(kind), error));
}

bool Application::HasSourceLines() const
{
    const SourceDebugContext& ctx = m_debuggerView->GetSourceDebugContext();
    return ctx.lines && ctx.lines->IsLoaded();
}

bool Application::BeginSourceStep(SourceStepKind kind, std::string& error)
{
    if (!m_emulatorView || !m_emulatorView->IsRunning()) {
        error = "the emulator is not running";
        return false;
    }
    SyncSourceDebugContext();
    const SourceDebugContext& ctx = m_debuggerView->GetSourceDebugContext();
    if (!ctx.lines || !ctx.lines->IsLoaded()) {
        error = "no line table is loaded (no sibling .elf with DWARF line info)";
        return false;
    }
    if (!m_emulatorView->IsPaused())
        m_emulatorView->TogglePause();
    if (m_sourceStepper.Active())
        CancelSourceStep("superseded by a new step");
    m_sourceStepper.TakeResult(); // superseded: not worth a line of its own
    // The step that ends it is reported by whoever ends it; nothing has yet.
    m_sourceStepEndedByBreak = false;
    if (!m_sourceStepper.Begin(kind, MakeSourceStepMachine(), error))
        return false;
    ServiceSourceStep(); // start stepping now; a short line is done before the frame ends
    return true;
}

bool Application::FilterSourceStepBreak()
{
    if (!m_sourceStepper.Running())
        return false;
    switch (m_sourceStepper.OnBreak()) {
        case SourceStepper::BreakVerdict::KeepRunning:
            return true;
        case SourceStepper::BreakVerdict::PauseHere:
            // Ours, mid-step: pause without a break banner; ServiceSourceStep carries on.
            m_emulatorView->PauseForStep();
            return true;
        case SourceStepper::BreakVerdict::Done:
        case SourceStepper::BreakVerdict::NotMine:
            // Reported as a break, the usual way: the banner, the views, GDB.
            m_sourceStepEndedByBreak = true;
            return false;
    }
    return false;
}

void Application::RearmSourceStep()
{
    if (m_sourceStepper.Running())
        m_sourceStepper.Rearm();
}

void Application::CancelSourceStep(const std::string& why)
{
    // The run's trace outlives the step otherwise: the next resume would stop at its target.
    if (m_sourceStepper.Running() && m_emulatorView)
        if (auto* emu = m_emulatorView->GetEmulator())
            emu->CancelDebugTrace();
    m_sourceStepper.Cancel(why);
}

void Application::ServiceSourceStep()
{
    if (m_sourceStepper.Active()) {
        const bool running = m_emulatorView && m_emulatorView->IsRunning();
        const bool paused = running && m_emulatorView->IsPaused();
        if (!running) {
            m_sourceStepper.Cancel("the emulator stopped");
        } else if (m_sourceStepper.Running() && paused) {
            CancelSourceStep("the machine was paused");
        } else if (m_sourceStepper.GetState() == SourceStepper::State::Stepping) {
            if (!paused) {
                CancelSourceStep("the machine was resumed");
            } else {
                const auto deadline = std::chrono::steady_clock::now() + kStepBudgetPerFrame;
                while (m_sourceStepper.GetState() == SourceStepper::State::Stepping &&
                       std::chrono::steady_clock::now() < deadline) {
                    if (m_sourceStepper.Pump(64))
                        break;
                }
            }
        }
    }

    auto result = m_sourceStepper.TakeResult();
    if (!result)
        return;
    SourceStepReport report;
    report.seq = ++m_sourceStepSeq;
    report.result = *result;
    report.text = DescribeSourceStep(*result);
    m_lastSourceStep = report;

    const bool stopped =
        result->stop != SourceStepStop::Cancelled && result->stop != SourceStepStop::Failed;
    if (stopped && !m_sourceStepEndedByBreak) {
        // Nothing has reported this stop: the step ended in a pause of our own.
        m_debuggerView->NotifySourceStep();
        m_gdbServer.NotifyStopped(GdbPacketHandler::StopReason::Trap, result->pc);
    }
    m_sourceStepEndedByBreak = false;
    if (auto* console = m_debuggerView->GetConsoleView())
        console->AddOutputLine(report.text);
}

std::string Application::DescribeSourceStep(const SourceStepResult& r)
{
    std::string where;
    if (r.where && r.where->line != 0) {
        where = fmt::format("{}:{}", FileName(r.where->file), r.where->line);
        if (auto text = m_debuggerView->SourceLineText(r.where->file, r.where->line)) {
            std::string t = *text;
            const size_t s = t.find_first_not_of(" \t");
            if (s != std::string::npos)
                where += "  " + t.substr(s);
        }
    } else {
        where = fmt::format("${:08X}", r.pc);
    }
    switch (r.stop) {
        case SourceStepStop::NewLine:
        case SourceStepStop::EnteredFunction:
        case SourceStepStop::Returned:
        case SourceStepStop::Finished:
            return where;
        case SourceStepStop::Breakpoint:
            return fmt::format("Stopped by a breakpoint at {}", where);
        case SourceStepStop::NoLineInfo:
        case SourceStepStop::Budget:
            return fmt::format("{} - {}", where, r.message);
        case SourceStepStop::Cancelled:
            return fmt::format("Step cancelled: {}", r.message);
        case SourceStepStop::Failed:
            return fmt::format("Step failed: {}", r.message);
    }
    return where;
}

std::optional<VariableFrame> Application::MakeVariableFrame(std::string& error)
{
    if (!m_emulatorView || !m_emulatorView->IsRunning()) {
        error = "the emulator is not running";
        return std::nullopt;
    }
    SyncSourceDebugContext();
    const SourceDebugContext& ctx = m_debuggerView->GetSourceDebugContext();
    if (!ctx.variables || !ctx.variables->IsLoaded()) {
        error = "no variable information is loaded (no sibling .elf with DWARF .debug_info)";
        return std::nullopt;
    }
    AmigaEmulator::CpuState cpu{};
    if (!m_emulatorView->GetCpuState(cpu)) {
        error = "the CPU registers cannot be read";
        return std::nullopt;
    }
    VariableFrame f;
    for (int i = 0; i < 8; ++i) {
        f.regs[static_cast<size_t>(i)] = cpu.d[i];
        f.regs[static_cast<size_t>(8 + i)] = cpu.a[i];
    }
    // Outside the program (a library, the ROM) there is no frame: globals still evaluate.
    f.linkPc = ctx.ToLink(cpu.pc).value_or(0xFFFFFFFFu);
    if (ctx.frames) {
        CfiRow row;
        if (f.linkPc != 0xFFFFFFFFu && ctx.frames->ResolveRow(f.linkPc, row) && row.cfaValid &&
            row.cfaReg < 16)
            f.cfa = f.regs[row.cfaReg] + static_cast<uint32_t>(row.cfaOffset);
    }
    auto mem = std::make_shared<ArMemoryAccess>();
    ui::BuildEmulatorMemoryAccess(*mem, m_emulatorView->GetEmulator());
    f.readMemory = [mem](uint32_t addr, uint8_t* out, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            bool ok = false;
            out[i] = mem->ReadByte(addr + static_cast<uint32_t>(i), &ok);
            if (!ok)
                return false;
        }
        return true;
    };
    const SourceDebugContext* pctx = &ctx;
    f.toRuntime = [pctx](uint32_t link) { return pctx->ToRuntime(link); };
    return f;
}

SourceDebugHooks Application::MakeSourceDebugHooks()
{
    SourceDebugHooks h;
    h.step = [this](SourceStepKind kind, std::string& error) {
        return BeginSourceStep(kind, error);
    };
    // A step that has ended is reported by the next ServiceSourceStep: active until then.
    h.stepActive = [this]() { return m_sourceStepper.Active() || m_sourceStepper.HasResult(); };
    h.lastStep = [this]() { return m_lastSourceStep; };
    h.resolveLocation = [this](const std::string& spec) {
        SyncSourceDebugContext();
        return ResolveCodeLocation(spec, m_debuggerView->GetSourceDebugContext(),
                                   m_debuggerView->GetProgramSymbols(true));
    };
    h.evaluate = [this](const std::string& expr, ValueFormat format) {
        VariableValue v;
        auto frame = MakeVariableFrame(v.error);
        if (!frame)
            return v;
        return m_debuggerView->GetSourceDebugContext().variables->Evaluate(expr, *frame, format);
    };
    h.locals = [this](std::string& function, std::vector<LocalVariable>& out, std::string& error) {
        auto frame = MakeVariableFrame(error);
        if (!frame)
            return false;
        if (frame->linkPc == 0xFFFFFFFFu) {
            error = "the pc is outside the program";
            return false;
        }
        const DebugVariables* vars = m_debuggerView->GetSourceDebugContext().variables;
        function = vars->FunctionAt(frame->linkPc);
        if (function.empty()) {
            error = fmt::format("no function covers the pc (link ${:08X})", frame->linkPc);
            return false;
        }
        out = vars->LocalsAt(frame->linkPc);
        return true;
    };
    return h;
}

} // namespace core
} // namespace adm
