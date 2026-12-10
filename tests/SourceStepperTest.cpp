#include <gtest/gtest.h>

#include "core/SourceStepper.h"

#include <map>
#include <optional>

using adm::core::SourcePosition;
using adm::core::SourceStepKind;
using adm::core::SourceStepMachine;
using adm::core::SourceStepper;
using adm::core::SourceStepStop;

namespace {

// A toy CPU: each address is one instruction that falls through, calls, returns or jumps.
struct Insn
{
    uint32_t next = 0;
    std::optional<uint32_t> call; // JSR target
    bool ret = false;
    bool rte = false;
    uint32_t line = 0; // 0 with noLine: no line information at all
    bool stmt = false;
    bool noLine = false;
    bool interruptOnce = false; // the first time it is stepped, an interrupt is taken instead
};

struct FakeCpu
{
    std::map<uint32_t, Insn> prog;
    std::map<uint32_t, uint8_t> mem;
    uint32_t pc = 0;
    uint32_t sp = 0x10000;
    uint32_t handler = 0x600;
    std::optional<uint32_t> breakpoint; // stops a run when reached
    std::optional<uint32_t> runTarget;
    bool runToRet = false;
    std::optional<std::pair<uint32_t, uint32_t>> caller;

    void Put32(uint32_t a, uint32_t v)
    {
        for (int i = 0; i < 4; ++i)
            mem[a + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
    }
    uint32_t Get32(uint32_t a)
    {
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i)
            v = (v << 8) | mem[a + i];
        return v;
    }
    void Step()
    {
        Insn& i = prog.at(pc);
        if (i.interruptOnce) {
            i.interruptOnce = false;
            sp -= 6; // 68000 exception frame: SR, then the pc to resume at
            mem[sp] = 0x20;
            mem[sp + 1] = 0x00;
            Put32(sp + 2, pc);
            pc = handler;
            return;
        }
        if (i.call) {
            sp -= 4;
            Put32(sp, i.next);
            pc = *i.call;
        } else if (i.ret) {
            pc = Get32(sp);
            sp += 4;
        } else if (i.rte) {
            pc = Get32(sp + 2);
            sp += 6;
        } else {
            pc = i.next;
        }
    }

    SourceStepMachine Machine()
    {
        SourceStepMachine m;
        m.pc = [this]() { return pc; };
        m.sp = [this]() { return sp; };
        m.supervisor = []() { return true; };
        m.readLong = [this](uint32_t a, uint32_t& out) {
            out = Get32(a);
            return true;
        };
        m.stepInstruction = [this]() {
            Step();
            return true;
        };
        m.stoppedByBreakpoint = []() { return false; };
        m.runTo = [this](uint32_t a) {
            runTarget = a;
            runToRet = false;
            return true;
        };
        m.runToReturn = [this]() {
            runToRet = true;
            runTarget.reset();
            return true;
        };
        m.callReturn = [this](uint32_t a) -> std::optional<uint32_t> {
            const Insn& i = prog.at(a);
            return i.call ? std::optional<uint32_t>(i.next) : std::nullopt;
        };
        m.isReturn = [this](uint32_t a) { return prog.at(a).ret; };
        m.isExceptionReturn = [this](uint32_t a) { return prog.at(a).rte; };
        m.lineAt = [this](uint32_t a) -> std::optional<SourcePosition> {
            const Insn& i = prog.at(a);
            if (i.noLine)
                return std::nullopt;
            SourcePosition p;
            p.file = "a.c";
            p.line = i.line;
            p.stmtStart = i.stmt;
            return p;
        };
        m.callerFrame = [this]() { return caller; };
        return m;
    }

    // What the app does: resume, and when the arranged stop (or a breakpoint) arrives, hand it
    // to the stepper; keep pumping while it is single-stepping.
    void Drive(SourceStepper& s)
    {
        for (int guard = 0; guard < 1000 && s.Active(); ++guard) {
            if (s.GetState() == SourceStepper::State::Stepping) {
                s.Pump(100);
                continue;
            }
            // Running: at least one instruction executes (the resume skips the break check).
            do {
                Step();
            } while (!(runTarget && pc == *runTarget) &&
                     !(runToRet && (prog.at(pc).ret || prog.at(pc).rte)) &&
                     !(breakpoint && pc == *breakpoint));
            const auto verdict = s.OnBreak();
            if (verdict == SourceStepper::BreakVerdict::NotMine ||
                verdict == SourceStepper::BreakVerdict::Done)
                break;
        }
    }
};

// main: 10 10 [11: call f] 11 12 [12: call lib] 13 [13: rts]
// f:    20 21 [21: rts]      lib: no lines, rts
FakeCpu Program()
{
    FakeCpu c;
    auto add = [&](uint32_t a, Insn i) { c.prog[a] = i; };
    add(0x100, {.next = 0x102, .line = 10, .stmt = true});
    add(0x102, {.next = 0x104, .line = 10});
    add(0x104, {.next = 0x108, .call = 0x200, .line = 11, .stmt = true});
    add(0x108, {.next = 0x10a, .line = 11});
    add(0x10a, {.next = 0x10c, .line = 12, .stmt = true});
    add(0x10c, {.next = 0x110, .call = 0x300, .line = 12});
    add(0x110, {.next = 0x112, .line = 13, .stmt = true});
    add(0x112, {.ret = true, .line = 13});
    add(0x200, {.next = 0x202, .line = 20, .stmt = true});
    add(0x202, {.next = 0x204, .line = 21, .stmt = true});
    add(0x204, {.ret = true, .line = 21});
    add(0x300, {.next = 0x302, .noLine = true});
    add(0x302, {.ret = true, .noLine = true});
    add(0x600, {.next = 0x602, .noLine = true});
    add(0x602, {.rte = true, .noLine = true});
    // the caller of main
    add(0x900, {.next = 0x904, .call = 0x100, .noLine = true});
    add(0x904, {.next = 0x904, .noLine = true});
    // main was called from 0x900
    c.sp -= 4;
    c.Put32(c.sp, 0x904);
    return c;
}

} // namespace

TEST(SourceStepperTest, NextStopsAtTheNextLine)
{
    FakeCpu c = Program();
    c.pc = 0x100;
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Over, c.Machine(), err)) << err;
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::NewLine);
    EXPECT_EQ(r->pc, 0x104u);
    EXPECT_EQ(r->instructions, 2u);
    EXPECT_FALSE(s.TakeResult()); // once
}

TEST(SourceStepperTest, NextRunsOverACallAndJudgesWhereItLands)
{
    FakeCpu c = Program();
    c.pc = 0x104;
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Over, c.Machine(), err)) << err;
    EXPECT_FALSE(s.Pump(100));      // the call starts a run...
    EXPECT_TRUE(s.Running());       // ...and the stepper waits for its stop
    EXPECT_EQ(c.runTarget, 0x108u); // the return address
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::NewLine);
    EXPECT_EQ(r->pc, 0x10au);
}

TEST(SourceStepperTest, StepEntersAFunctionWithLines)
{
    FakeCpu c = Program();
    c.pc = 0x104;
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Into, c.Machine(), err)) << err;
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::EnteredFunction);
    EXPECT_EQ(r->pc, 0x200u);
}

TEST(SourceStepperTest, StepComesBackOutOfAFunctionWithoutLines)
{
    FakeCpu c = Program();
    c.pc = 0x10a;
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Into, c.Machine(), err)) << err;
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    // Line 13 starts right at the return address: judged on arrival, not stepped past.
    EXPECT_EQ(r->stop, SourceStepStop::NewLine);
    EXPECT_EQ(r->pc, 0x110u);
}

TEST(SourceStepperTest, SteppingOffTheEndStopsInTheCaller)
{
    FakeCpu c = Program();
    c.pc = 0x104;
    c.Step(); // into f
    c.Step(); // 0x202, line 21
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Over, c.Machine(), err)) << err;
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::Returned);
    EXPECT_EQ(r->pc, 0x108u); // mid-line in the caller, just after the call
}

TEST(SourceStepperTest, FinishRunsToTheReturnAddressTheFrameNames)
{
    FakeCpu c = Program();
    c.pc = 0x104;
    c.Step(); // into f; sp points at the return address
    c.caller = std::make_pair(0x108u, c.sp + 4);
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Out, c.Machine(), err)) << err;
    EXPECT_TRUE(s.Running());
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::Finished);
    EXPECT_EQ(r->pc, 0x108u);
}

TEST(SourceStepperTest, FinishWithoutCfiWatchesReturnInstructions)
{
    FakeCpu c = Program();
    c.pc = 0x104;
    c.Step(); // into f, no call-frame information
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Out, c.Machine(), err)) << err;
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::Finished);
    EXPECT_EQ(r->pc, 0x108u);
}

TEST(SourceStepperTest, TheMiddleOfAnotherLineBecomesTheLineBeingStepped)
{
    FakeCpu c;
    c.prog[0x500] = {.next = 0x510, .line = 50, .stmt = true};
    c.prog[0x510] = {.next = 0x512, .line = 51}; // jumped into mid-line
    c.prog[0x512] = {.next = 0x514, .line = 51};
    c.prog[0x514] = {.next = 0x516, .line = 52, .stmt = true};
    c.prog[0x516] = {.next = 0x516, .line = 52};
    c.pc = 0x500;
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Over, c.Machine(), err)) << err;
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->pc, 0x514u);
}

TEST(SourceStepperTest, AnInterruptDuringAStepIsRunBackFrom)
{
    FakeCpu c = Program();
    c.pc = 0x100;
    c.prog[0x102].interruptOnce = true;
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Over, c.Machine(), err)) << err;
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::NewLine);
    EXPECT_EQ(r->pc, 0x104u);
}

TEST(SourceStepperTest, ABreakpointInsideACallEndsTheStep)
{
    FakeCpu c = Program();
    c.pc = 0x104;
    c.breakpoint = 0x202;
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Over, c.Machine(), err)) << err;
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::Breakpoint);
    EXPECT_EQ(r->pc, 0x202u);
}

TEST(SourceStepperTest, ADeeperActivationAtTheReturnAddressDoesNotCount)
{
    FakeCpu c = Program();
    c.pc = 0x104;
    c.Step(); // into f
    const uint32_t cfa = c.sp + 4;
    c.caller = std::make_pair(0x108u, cfa);
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Out, c.Machine(), err)) << err;
    // Arrive at the address with a7 below the frame: a recursive activation.
    c.pc = 0x108;
    c.sp = cfa - 64;
    EXPECT_EQ(s.OnBreak(), SourceStepper::BreakVerdict::KeepRunning);
    EXPECT_TRUE(s.Running());
    c.sp = cfa;
    EXPECT_EQ(s.OnBreak(), SourceStepper::BreakVerdict::Done);
}

TEST(SourceStepperTest, RefusesToStepWhereThereAreNoLines)
{
    FakeCpu c = Program();
    c.pc = 0x300;
    SourceStepper s;
    std::string err;
    EXPECT_FALSE(s.Begin(SourceStepKind::Over, c.Machine(), err));
    EXPECT_NE(err.find("no line information"), std::string::npos);
    EXPECT_FALSE(s.Active());
}

TEST(SourceStepperTest, CancelReportsIt)
{
    FakeCpu c = Program();
    c.pc = 0x104;
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Over, c.Machine(), err)) << err;
    s.Pump(10);
    ASSERT_TRUE(s.Running());
    s.Cancel("the user resumed");
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::Cancelled);
    EXPECT_EQ(r->message, "the user resumed");
    EXPECT_EQ(s.OnBreak(), SourceStepper::BreakVerdict::NotMine);
}

TEST(SourceStepperTest, FinishOnTheReturnItselfStepsIt)
{
    FakeCpu c = Program();
    c.pc = 0x104;
    c.Step(); // into f
    c.Step(); // 0x202
    c.Step(); // 0x204: the rts
    SourceStepper s;
    std::string err;
    ASSERT_TRUE(s.Begin(SourceStepKind::Out, c.Machine(), err)) << err;
    EXPECT_FALSE(s.Running()); // no run: it would resume past the rts unchecked
    c.Drive(s);
    auto r = s.TakeResult();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->stop, SourceStepStop::Finished);
    EXPECT_EQ(r->pc, 0x108u);
}
