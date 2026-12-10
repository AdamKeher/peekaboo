#include "SourceStepper.h"

#include <fmt/format.h>

namespace adm::core {

const char* SourceStepKindName(SourceStepKind kind)
{
    switch (kind) {
        case SourceStepKind::Into:
            return "step";
        case SourceStepKind::Over:
            return "next";
        case SourceStepKind::Out:
            return "finish";
    }
    return "?";
}

const char* SourceStepStopName(SourceStepStop stop)
{
    switch (stop) {
        case SourceStepStop::NewLine:
            return "new line";
        case SourceStepStop::EnteredFunction:
            return "entered function";
        case SourceStepStop::Returned:
            return "returned";
        case SourceStepStop::Finished:
            return "finished";
        case SourceStepStop::Breakpoint:
            return "breakpoint";
        case SourceStepStop::NoLineInfo:
            return "no line information";
        case SourceStepStop::Budget:
            return "instruction budget";
        case SourceStepStop::Cancelled:
            return "cancelled";
        case SourceStepStop::Failed:
            return "failed";
    }
    return "?";
}

bool SourceStepper::Begin(SourceStepKind kind, SourceStepMachine machine, std::string& outError)
{
    if (Active())
        Cancel("superseded by a new step");
    m_m = std::move(machine);
    m_kind = kind;
    m_count = 0;
    m_result.reset();
    m_finishOnArrival = false;
    m_stepOverReturn = false;
    m_checkArrival = false;
    m_targetSp = 0;

    const uint32_t pc = m_m.pc();
    m_startSp = m_m.sp();
    m_startSupervisor = m_m.supervisor ? m_m.supervisor() : false;

    if (kind == SourceStepKind::Out) {
        if (auto caller = m_m.callerFrame ? m_m.callerFrame() : std::nullopt) {
            m_target = caller->first;
            m_targetSp = caller->second;
            m_finishOnArrival = true;
            if (!m_m.runTo(m_target)) {
                outError = "the machine cannot be run to the return address";
                return false;
            }
            m_state = State::RunningToAddress;
            return true;
        }
        // No call-frame information: watch return instructions until one pops this frame.
        if (m_m.isReturn(pc)) {
            // Already on it. A run never checks the instruction it resumes on.
            m_stepOverReturn = true;
            m_state = State::Stepping;
            return true;
        }
        if (!m_m.runToReturn()) {
            outError = "the machine cannot be run to a return instruction";
            return false;
        }
        m_state = State::RunningToReturn;
        return true;
    }

    const auto pos = m_m.lineAt(pc);
    if (!pos || pos->line == 0) {
        outError = fmt::format("no line information at ${:08X}", pc);
        return false;
    }
    m_line = pos->line;
    m_fileId = pos->fileId;
    m_state = State::Stepping;
    return true;
}

void SourceStepper::Finish(SourceStepStop stop, std::string message)
{
    SourceStepResult r;
    r.kind = m_kind;
    r.stop = stop;
    r.instructions = m_count;
    r.message = std::move(message);
    if (m_m.pc) {
        r.pc = m_m.pc();
        if (m_m.lineAt)
            r.where = m_m.lineAt(r.pc);
    }
    m_result = std::move(r);
    m_state = State::Idle;
}

void SourceStepper::Cancel(const std::string& why)
{
    if (!Active())
        return;
    Finish(SourceStepStop::Cancelled, why);
}

std::optional<SourceStepResult> SourceStepper::TakeResult()
{
    auto r = std::move(m_result);
    m_result.reset();
    return r;
}

bool SourceStepper::RunBackTo(uint32_t addr, uint32_t sp)
{
    m_target = addr;
    m_targetSp = sp;
    m_finishOnArrival = false;
    if (!m_m.runTo(addr)) {
        Finish(SourceStepStop::Failed, "the machine cannot be run to the return address");
        return false;
    }
    m_state = State::RunningToAddress;
    return true;
}

bool SourceStepper::CheckPosition(uint32_t now)
{
    const auto pos = m_m.lineAt(now);
    if (!pos) {
        Finish(SourceStepStop::NoLineInfo,
               fmt::format("ran into ${:08X}, which has no line information", now));
        return true;
    }
    if (pos->line == 0)
        return false;
    const bool otherLine = pos->line != m_line || pos->fileId != m_fileId;
    if (otherLine && pos->stmtStart) {
        Finish(SourceStepStop::NewLine);
        return true;
    }
    if (otherLine) {
        // The middle of another line: that becomes the line being stepped.
        m_line = pos->line;
        m_fileId = pos->fileId;
    }
    return false;
}

bool SourceStepper::Pump(size_t maxInstructions)
{
    if (m_state != State::Stepping)
        return false;
    if (m_checkArrival) {
        m_checkArrival = false;
        if (CheckPosition(m_m.pc()))
            return true;
    }
    for (size_t i = 0; i < maxInstructions; ++i) {
        const uint32_t pc = m_m.pc();

        if (m_stepOverReturn) {
            // finish without CFI: we stopped on the return that pops this frame.
            m_stepOverReturn = false;
            if (!m_m.stepInstruction()) {
                Finish(SourceStepStop::Failed, "the machine could not be stepped");
                return true;
            }
            ++m_count;
            Finish(SourceStepStop::Finished);
            return true;
        }

        const auto call = m_m.callReturn(pc);
        if (call && m_kind != SourceStepKind::Into) {
            // Run over the call: a7 now is a7 after it returns.
            return !RunBackTo(*call, m_m.sp());
        }

        const uint32_t spBefore = m_m.sp();
        const bool wasReturn = m_m.isReturn(pc);
        if (!m_m.stepInstruction()) {
            Finish(SourceStepStop::Failed, "the machine could not be stepped");
            return true;
        }
        ++m_count;
        if (m_m.stoppedByBreakpoint && m_m.stoppedByBreakpoint()) {
            Finish(SourceStepStop::Breakpoint);
            return true;
        }
        const uint32_t now = m_m.pc();

        if (call) {
            // step into: stop at the function's first instruction if it has a line, else come
            // straight back out of it.
            if (auto pos = m_m.lineAt(now); pos && pos->line != 0) {
                Finish(SourceStepStop::EnteredFunction);
                return true;
            }
            return !RunBackTo(*call, spBefore);
        }

        if (wasReturn && m_m.sp() > m_startSp) {
            // Stepped off the end of the function: stop in the caller, as GDB does.
            Finish(SourceStepStop::Returned);
            return true;
        }

        if (!m_m.lineAt(now)) {
            // An interrupt taken during the step: the handler has no lines, and its exception
            // frame (SR, then the pc to resume at) names the way back.
            uint32_t stacked = 0;
            if (m_m.readLong && m_m.readLong(m_m.sp() + 2, stacked) && stacked >= pc &&
                stacked <= pc + 10) {
                return !RunBackTo(stacked, 0);
            }
        }
        if (CheckPosition(now))
            return true;
        if (m_count >= kMaxInstructions) {
            Finish(SourceStepStop::Budget,
                   fmt::format("still on line {} after {} instructions", m_line, m_count));
            return true;
        }
    }
    return false;
}

bool SourceStepper::Rearm()
{
    bool ok = true;
    if (m_state == State::RunningToAddress)
        ok = m_m.runTo(m_target);
    else if (m_state == State::RunningToReturn)
        ok = m_m.runToReturn();
    if (!ok)
        Finish(SourceStepStop::Failed, "the machine cannot be run on");
    return ok;
}

SourceStepper::BreakVerdict SourceStepper::OnBreak()
{
    if (m_state == State::RunningToAddress) {
        const uint32_t pc = m_m.pc();
        if (pc != m_target) {
            // A breakpoint or watchpoint inside what we were running over.
            Finish(SourceStepStop::Breakpoint);
            return BreakVerdict::NotMine;
        }
        if (m_targetSp != 0 && m_m.sp() < m_targetSp) {
            // A deeper activation passing through the same address: keep going.
            if (!m_m.runTo(m_target)) {
                Finish(SourceStepStop::Failed, "the machine cannot be run to the return address");
                return BreakVerdict::NotMine;
            }
            return BreakVerdict::KeepRunning;
        }
        if (m_finishOnArrival) {
            Finish(SourceStepStop::Finished);
            return BreakVerdict::Done;
        }
        // Back from a call or an interrupt: carry on stepping the line, from here.
        m_state = State::Stepping;
        m_checkArrival = true;
        return BreakVerdict::PauseHere;
    }
    if (m_state == State::RunningToReturn) {
        const uint32_t pc = m_m.pc();
        const bool isFunctionReturn = m_m.isReturn(pc);
        if (!isFunctionReturn) {
            // An RTE (an interrupt finishing) stops the run too; anything else is a breakpoint.
            const bool rte = m_m.isExceptionReturn && m_m.isExceptionReturn(pc);
            if (!rte) {
                Finish(SourceStepStop::Breakpoint);
                return BreakVerdict::NotMine;
            }
        } else {
            const bool sameStack = !m_m.supervisor || m_m.supervisor() == m_startSupervisor;
            if (sameStack && m_m.sp() >= m_startSp) {
                m_stepOverReturn = true;
                m_state = State::Stepping;
                return BreakVerdict::PauseHere;
            }
        }
        if (!m_m.runToReturn()) {
            Finish(SourceStepStop::Failed, "the machine cannot be run to a return instruction");
            return BreakVerdict::NotMine;
        }
        return BreakVerdict::KeepRunning;
    }
    return BreakVerdict::NotMine;
}

} // namespace adm::core
