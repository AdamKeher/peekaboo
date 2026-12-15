#include "core/Machine.h"
#include "core/McpToolHandler.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

// core::Machine without a core: the order its break filter consults a host's filters in, what a
// new machine does to the breakpoints, and the calls that must be safe with nothing running. The
// running paths are covered end to end by headless_mcp_roundtrip and by the emulator tests.
namespace {

using adm::core::DosBreakRule;
using adm::core::Machine;

struct MachineFixture : ::testing::Test
{
    // The emulator inside is several MB; never on the stack.
    std::unique_ptr<Machine> machine = std::make_unique<Machine>();
    std::vector<std::string> events;
};

DosBreakRule OpenRule()
{
    DosBreakRule r;
    r.library = "dos.library";
    r.function = "Open";
    r.lvo = 30;
    r.entryPc = 0x00F80000;
    r.argReg = "d1";
    r.argType = adm::core::LvoArgType::BStr;
    return r;
}

TEST_F(MachineFixture, ANewMachineIsNotRunning)
{
    EXPECT_FALSE(machine->IsRunning());
    EXPECT_FALSE(machine->IsPaused());
    EXPECT_FALSE(machine->Emulator().IsCoreLoaded());
    EXPECT_TRUE(machine->Breakpoints().GetEntries().empty());
    EXPECT_TRUE(machine->DosBreaks().Empty());
}

TEST_F(MachineFixture, ItsPartsAreOneMachines)
{
    // The run control drives this machine's emulator, and the breakpoints reach it through
    // that run control: an entry added while stopped is kept for the machine to come.
    EXPECT_EQ(machine->Run().Emulator(), &machine->Emulator());
    EXPECT_TRUE(machine->Breakpoints().AddBreakpointAt(0x00001000, "PC"));
    EXPECT_EQ(machine->Breakpoints().GetEntries().size(), 1u);
}

TEST_F(MachineFixture, TheFilterBeforeTheBuiltinOneCanSwallowAStop)
{
    machine->SetBreakFilter(Machine::BreakStage::BeforeBuiltin, [this]() {
        events.push_back("before");
        return true;
    });
    machine->SetBreakFilter(Machine::BreakStage::AfterBuiltin, [this]() {
        events.push_back("after");
        return true;
    });
    machine->SetOnBreakSwallowed([this]() { events.push_back("swallowed"); });

    // The run control asks the machine's filter when a break fires.
    ASSERT_TRUE(machine->Run().debugBreakFilter);
    EXPECT_TRUE(machine->Run().debugBreakFilter());
    // The first to say so ends it, and "swallowed" is the built-in filter's alone.
    EXPECT_EQ(events, (std::vector<std::string>{"before"}));
}

TEST_F(MachineFixture, TheFilterAfterTheBuiltinOneIsAskedLast)
{
    machine->SetBreakFilter(Machine::BreakStage::BeforeBuiltin, [this]() {
        events.push_back("before");
        return false;
    });
    machine->SetBreakFilter(Machine::BreakStage::AfterBuiltin, [this]() {
        events.push_back("after");
        return true;
    });
    machine->SetOnBreakSwallowed([this]() { events.push_back("swallowed"); });

    // With nothing running the built-in filter has no watchpoint or DOS break to consume.
    EXPECT_TRUE(machine->Run().debugBreakFilter());
    EXPECT_EQ(events, (std::vector<std::string>{"before", "after"}));
}

TEST_F(MachineFixture, WithNoFiltersAStopIsAStop)
{
    EXPECT_FALSE(machine->Run().debugBreakFilter());

    // A DOS breakpoint with no stopped CPU to judge it against does not swallow anything.
    std::string error;
    ASSERT_NE(machine->DosBreaks().Add(OpenRule(), error), 0) << error;
    EXPECT_FALSE(machine->Run().debugBreakFilter());
}

TEST_F(MachineFixture, AStopReachesTheHost)
{
    machine->SetOnDebugBreak([this]() { events.push_back("break"); });
    ASSERT_TRUE(machine->Run().onDebugBreak);
    machine->Run().onDebugBreak();
    EXPECT_EQ(events, (std::vector<std::string>{"break"}));
}

TEST_F(MachineFixture, ANewMachineDropsDosBreakpointsAndKeepsTheOthers)
{
    std::string error;
    ASSERT_NE(machine->DosBreaks().Add(OpenRule(), error), 0) << error;
    ASSERT_TRUE(machine->Breakpoints().AddBreakpointAt(0x00002000, "PC"));
    machine->SetOnNewMachine([this]() {
        // The machine's own bookkeeping is done by the time the host hears.
        events.push_back(machine->DosBreaks().Empty() ? "new, dos cleared" : "new, dos kept");
    });

    machine->NotifyStarted();

    EXPECT_EQ(events, (std::vector<std::string>{"new, dos cleared"}));
    // Library bases die with the old machine; a PC breakpoint is set again in the new one.
    EXPECT_EQ(machine->Breakpoints().GetEntries().size(), 1u);
}

TEST_F(MachineFixture, StopWithNothingRunningClearsTheRunState)
{
    machine->Run().SetPaused(true);
    ASSERT_TRUE(machine->IsPaused());
    machine->Stop();
    EXPECT_FALSE(machine->IsPaused());
    EXPECT_FALSE(machine->Run().IsRunUntilFramePending());
    EXPECT_FALSE(machine->IsRunning());
}

TEST_F(MachineFixture, AHostFrameWithNothingRunningDoesNothing)
{
    ASSERT_TRUE(machine->Breakpoints().AddBreakpointAt(0x00003000, "PC"));
    machine->BeginHostFrame();
    EXPECT_FALSE(machine->Step());
    EXPECT_EQ(machine->Breakpoints().GetEntries().size(), 1u);
}

TEST_F(MachineFixture, HostHooksDriveTheMachine)
{
    adm::core::McpHost host;
    adm::core::WireMachineHostHooks(host, machine.get());
    EXPECT_FALSE(host.isRunning());
    EXPECT_TRUE(host.addBreakpoint(0x00004000));
    ASSERT_EQ(machine->Breakpoints().GetEntries().size(), 1u);
    EXPECT_TRUE(host.removeBreakpoint(0x00004000));
    EXPECT_TRUE(machine->Breakpoints().GetEntries().empty());
}

TEST(MachineHostHooks, WiredToNothingEveryHookIsSafe)
{
    adm::core::McpHost host;
    adm::core::WireMachineHostHooks(host, static_cast<Machine*>(nullptr));
    EXPECT_FALSE(host.isRunning());
    EXPECT_FALSE(host.isPaused());
    host.pause();
    host.resume();
    EXPECT_FALSE(host.addBreakpoint(0x1000));
    EXPECT_TRUE(host.listBreakpoints().empty());
}

} // namespace
