// The source-level debugger over a running machine. Lifted from the application
// (ApplicationSourceDebug.cpp) so peekaboo-headless steps, prints and resolves locations with the
// same code.
#include "SourceDebugEngine.h"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "AmigaEmulator.h"
#include "ArMemoryAccess.h"
#include "BreakpointModel.h"
#include "CodeLocation.h"
#include "DebugFrame.h"
#include "DebugLines.h"
#include "DebugVariables.h"
#include "EmulatorMemoryAccess.h"
#include "MachineRunControl.h"
#include "ProgramSymbols.h"
#include "SourceDebugContext.h"

namespace adm::core {

namespace {

// How long one frame may spend single-stepping a source line before handing the frame back to
// the host. The rest of the line is stepped on the next frame.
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

const SourceDebugContext& EmptyContext()
{
    static const SourceDebugContext empty;
    return empty;
}

} // namespace

bool SourceDebugEngine::Running() const { return m_deps.run && m_deps.run->IsRunning(); }

bool SourceDebugEngine::Paused() const { return Running() && m_deps.run->IsPaused(); }

const SourceDebugContext& SourceDebugEngine::Context() const
{
    return m_deps.context ? m_deps.context() : EmptyContext();
}

bool SourceDebugEngine::HasSourceLines() const
{
    const SourceDebugContext& ctx = Context();
    return ctx.lines && ctx.lines->IsLoaded();
}

SourceStepMachine SourceDebugEngine::MakeStepMachine()
{
    SourceStepMachine m;
    auto emulator = m_deps.emulator;
    MachineRunControl* run = m_deps.run;
    BreakpointModel* bps = m_deps.breakpoints;
    auto running = [run]() { return run && run->IsRunning(); };
    auto cpu = [emulator, running]() {
        AmigaEmulator::CpuState st{};
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
        if (emu && running())
            emu->GetCpuState(st);
        return st;
    };
    m.pc = [cpu]() { return cpu().pc; };
    m.sp = [cpu]() { return cpu().a[7]; };
    m.supervisor = [cpu]() { return (cpu().sr & 0x2000) != 0; };
    m.readLong = [emulator](uint32_t addr, uint32_t& out) {
        ArMemoryAccess mem;
        BuildEmulatorMemoryAccess(mem, emulator ? emulator() : nullptr);
        bool ok = false;
        out = mem.ReadLong(addr, &ok);
        return ok;
    };

    // A breakpoint the user set, at the address a single step lands on: GDB stops there, and
    // the core never would (a step resumes past the breakpoint at the pc it starts from).
    std::vector<uint32_t> userBreaks;
    if (bps) {
        for (const auto& b : bps->ListPcBreakpoints())
            if (b.enabled && !b.condEnabled)
                userBreaks.push_back(b.addr);
    }

    m.stepInstruction = [emulator, run]() {
        if (!run || !run->IsRunning() || !run->IsPaused())
            return false;
        run->StepInstruction();
        // Every step ends in a debug stop; take it, which also latches a watchpoint hit.
        if (AmigaEmulator* emu = emulator ? emulator() : nullptr)
            emu->IsDebugBreakPending();
        return true;
    };
    m.stoppedByBreakpoint = [emulator, bps, userBreaks, cpu]() {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
        if (!emu)
            return false;
        AmigaEmulator::MemwatchHit hit;
        if (emu->GetLastMemwatchHit(hit)) {
            // The same judgement the break filter makes: a watchpoint told to ignore this
            // address, or one that only logs, does not stop anything.
            if (bps && (bps->ConsumeLogModeBreak() || bps->ConsumeIgnoredWatchBreak()))
                return false;
            return true;
        }
        const uint32_t pc = cpu().pc;
        return std::find(userBreaks.begin(), userBreaks.end(), pc) != userBreaks.end();
    };
    m.runTo = [emulator, run](uint32_t addr) {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
        if (!emu || !run)
            return false;
        // UAE's PC-range trace: stops when start <= pc < end.
        std::string out;
        if (!emu->ExecuteDebugCommand(fmt::format("f {:x} {:x}", addr, addr + 1), out))
            return false;
        return run->ResumeForStep();
    };
    m.runToReturn = [emulator, run]() {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
        if (!emu || !run)
            return false;
        // Stops at RTS, RTE or RTR.
        std::string out;
        if (!emu->ExecuteDebugCommand("fi", out))
            return false;
        return run->ResumeForStep();
    };
    m.callReturn = [emulator](uint32_t pc) -> std::optional<uint32_t> {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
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
    auto opcodeAt = [emulator](uint32_t pc) -> std::optional<uint16_t> {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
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
    m.lineAt = [this](uint32_t pc) -> std::optional<SourcePosition> {
        const SourceDebugContext& ctx = Context();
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
    m.callerFrame = [this, cpu,
                     read = m.readLong]() -> std::optional<std::pair<uint32_t, uint32_t>> {
        const SourceDebugContext& ctx = Context();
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

bool SourceDebugEngine::BeginStep(SourceStepKind kind, std::string& error)
{
    if (!Running()) {
        error = "the emulator is not running";
        return false;
    }
    if (m_deps.syncContext)
        m_deps.syncContext();
    if (!HasSourceLines()) {
        error = "no line table is loaded (no sibling .elf with DWARF line info)";
        return false;
    }
    if (!m_deps.run->IsPaused())
        m_deps.run->TogglePause();
    if (m_stepper.Active())
        Cancel("superseded by a new step");
    m_stepper.TakeResult(); // superseded: not worth a line of its own
    // The step that ends it is reported by whoever ends it; nothing has yet.
    m_endedByBreak = false;
    if (!m_stepper.Begin(kind, MakeStepMachine(), error))
        return false;
    Service(); // start stepping now; a short line is done before the frame ends
    return true;
}

bool SourceDebugEngine::FilterBreak()
{
    if (!m_stepper.Running())
        return false;
    switch (m_stepper.OnBreak()) {
        case SourceStepper::BreakVerdict::KeepRunning:
            return true;
        case SourceStepper::BreakVerdict::PauseHere:
            // Ours, mid-step: pause without a break banner; Service() carries on.
            m_deps.run->PauseForStep();
            return true;
        case SourceStepper::BreakVerdict::Done:
        case SourceStepper::BreakVerdict::NotMine:
            // Reported as a break, the usual way.
            m_endedByBreak = true;
            return false;
    }
    return false;
}

void SourceDebugEngine::Rearm()
{
    if (m_stepper.Running())
        m_stepper.Rearm();
}

void SourceDebugEngine::Cancel(const std::string& why)
{
    // The run's trace outlives the step otherwise: the next resume would stop at its target.
    if (m_stepper.Running())
        if (AmigaEmulator* emu = Emu())
            emu->CancelDebugTrace();
    m_stepper.Cancel(why);
}

void SourceDebugEngine::Service()
{
    if (m_stepper.Active()) {
        const bool running = Running();
        const bool paused = Paused();
        if (!running) {
            m_stepper.Cancel("the emulator stopped");
        } else if (m_stepper.Running() && paused) {
            Cancel("the machine was paused");
        } else if (m_stepper.GetState() == SourceStepper::State::Stepping) {
            if (!paused) {
                Cancel("the machine was resumed");
            } else {
                const auto deadline = std::chrono::steady_clock::now() + kStepBudgetPerFrame;
                while (m_stepper.GetState() == SourceStepper::State::Stepping &&
                       std::chrono::steady_clock::now() < deadline) {
                    if (m_stepper.Pump(64))
                        break;
                }
            }
        }
    }

    auto result = m_stepper.TakeResult();
    if (!result)
        return;
    SourceStepReport report;
    report.seq = ++m_seq;
    report.result = *result;
    report.text = Describe(*result);
    m_lastStep = report;

    const bool stopped =
        result->stop != SourceStepStop::Cancelled && result->stop != SourceStepStop::Failed;
    const bool unreported = stopped && !m_endedByBreak;
    m_endedByBreak = false;
    if (m_deps.onStepEnded)
        m_deps.onStepEnded(report, stopped, unreported);
}

std::string SourceDebugEngine::Describe(const SourceStepResult& r) const
{
    std::string where;
    if (r.where && r.where->line != 0) {
        where = fmt::format("{}:{}", FileName(r.where->file), r.where->line);
        if (m_deps.sourceLine) {
            if (auto text = m_deps.sourceLine(r.where->file, r.where->line)) {
                std::string t = *text;
                const size_t s = t.find_first_not_of(" \t");
                if (s != std::string::npos)
                    where += "  " + t.substr(s);
            }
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

std::optional<VariableFrame> SourceDebugEngine::MakeVariableFrame(std::string& error) const
{
    AmigaEmulator* emu = Emu();
    if (!emu || !Running()) {
        error = "the emulator is not running";
        return std::nullopt;
    }
    if (m_deps.syncContext)
        m_deps.syncContext();
    const SourceDebugContext& ctx = Context();
    if (!ctx.variables || !ctx.variables->IsLoaded()) {
        error = "no variable information is loaded (no sibling .elf with DWARF .debug_info)";
        return std::nullopt;
    }
    AmigaEmulator::CpuState cpu{};
    if (!emu->GetCpuState(cpu)) {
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
    BuildEmulatorMemoryAccess(*mem, emu);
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

SourceDebugHooks SourceDebugEngine::MakeHooks()
{
    SourceDebugHooks h;
    h.step = [this](SourceStepKind kind, std::string& error) { return BeginStep(kind, error); };
    // A step that has ended is reported by the next Service(): active until then.
    h.stepActive = [this]() { return m_stepper.Active() || m_stepper.HasResult(); };
    h.lastStep = [this]() { return m_lastStep; };
    h.resolveLocation = [this](const std::string& spec) {
        if (m_deps.syncContext)
            m_deps.syncContext();
        static const std::vector<ProgramSymbol> kNone;
        return ResolveCodeLocation(spec, Context(),
                                   m_deps.programSymbols ? m_deps.programSymbols() : kNone);
    };
    h.evaluate = [this](const std::string& expr, ValueFormat format) {
        VariableValue v;
        auto frame = MakeVariableFrame(v.error);
        if (!frame)
            return v;
        return Context().variables->Evaluate(expr, *frame, format);
    };
    h.locals = [this](std::string& function, std::vector<LocalVariable>& out, std::string& error) {
        auto frame = MakeVariableFrame(error);
        if (!frame)
            return false;
        if (frame->linkPc == 0xFFFFFFFFu) {
            error = "the pc is outside the program";
            return false;
        }
        const DebugVariables* vars = Context().variables;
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

} // namespace adm::core
