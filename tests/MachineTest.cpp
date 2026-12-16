#include "core/Machine.h"
#include "core/McpToolHandler.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// core::Machine without a core: who it tells and in what order, the order its break filter
// consults a host's filters in, what a new machine does to the breakpoints, and the calls that
// must be safe with nothing running. The running paths are covered end to end by
// headless_mcp_roundtrip and by the emulator tests.
namespace {

using adm::core::DosBreakRule;
using adm::core::Machine;
using adm::core::MachineListener;
using adm::core::Subscription;

// Writes what it hears, under its own name, into a log shared with the other listeners.
struct Recorder : MachineListener
{
    Recorder(std::string who, std::vector<std::string>& log) : name(std::move(who)), events(log) {}
    void OnNewMachine() override { events.push_back(name + ":new"); }
    void OnWillRun() override { events.push_back(name + ":willRun"); }
    void OnPaused() override { events.push_back(name + ":paused"); }
    void OnAdvanced() override { events.push_back(name + ":advanced"); }
    void OnMachineRan() override { events.push_back(name + ":ran"); }
    void OnFrameComplete(uint64_t frame) override
    {
        events.push_back(name + ":frame" + std::to_string(frame));
    }
    void OnDebugBreak() override { events.push_back(name + ":break"); }
    void OnBreakSwallowed() override { events.push_back(name + ":swallowed"); }
    void OnWillRestoreState() override { events.push_back(name + ":willRestore"); }
    void OnStateRestored() override { events.push_back(name + ":restored"); }

    std::string name;
    std::vector<std::string>& events;
};

struct MachineFixture : ::testing::Test
{
    using Events = std::vector<std::string>;

    // The emulator inside is several MB; never on the stack. Its saved states go nowhere near
    // the profile.
    std::unique_ptr<Machine> machine = std::make_unique<Machine>(
        std::filesystem::temp_directory_path() / "peekaboo_test_machine_states");
    Events events;

    // What the run control does when a break fires: asks the machine's filter.
    bool BreakIsSwallowed() { return machine->Run().debugBreakFilter(); }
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

// --- listeners ---------------------------------------------------------------------------

TEST_F(MachineFixture, ListenersHearInTheOrderTheyRegistered)
{
    Recorder window("window", events), debugger("debugger", events);
    const Subscription first = machine->Listen(window);
    const Subscription second = machine->Listen(debugger);

    machine->Run().TogglePause(); // pauses
    machine->Run().TogglePause(); // resumes
    EXPECT_EQ(events,
              (Events{"window:paused", "debugger:paused", "window:willRun", "debugger:willRun"}));
}

TEST_F(MachineFixture, AStopReachesEveryListener)
{
    Recorder window("window", events), gdb("gdb", events);
    const Subscription first = machine->Listen(window);
    const Subscription second = machine->Listen(gdb);

    ASSERT_TRUE(machine->Run().onDebugBreak);
    machine->Run().onDebugBreak();
    EXPECT_EQ(events, (Events{"window:break", "gdb:break"}));
}

TEST_F(MachineFixture, EveryWholeFrameReachesEveryListener)
{
    // The emulator has one frame-complete slot; the machine takes it for all its listeners. With
    // no core there is no frame to complete, so this says only that nothing fires by itself.
    Recorder timeline("timeline", events);
    const Subscription listening = machine->Listen(timeline);
    machine->BeginHostFrame();
    EXPECT_FALSE(machine->Step());
    EXPECT_TRUE(events.empty());
}

TEST_F(MachineFixture, ADroppedSubscriptionStopsTheCalls)
{
    Recorder window("window", events), debugger("debugger", events);
    Subscription first = machine->Listen(window);
    const Subscription second = machine->Listen(debugger);

    first.Reset();
    EXPECT_FALSE(first);
    machine->Run().TogglePause();
    EXPECT_EQ(events, (Events{"debugger:paused"}));
}

TEST_F(MachineFixture, AListenerMayLeaveFromInsideACallback)
{
    struct LeavesOnPause : MachineListener
    {
        void OnPaused() override
        {
            ++pauses;
            self.Reset();
        }
        int pauses = 0;
        Subscription self;
    } leaver;
    Recorder after("after", events);
    leaver.self = machine->Listen(leaver);
    const Subscription second = machine->Listen(after);

    machine->Run().TogglePause(); // the listener after the one that left is still told
    machine->Run().TogglePause();
    machine->Run().TogglePause();
    EXPECT_EQ(leaver.pauses, 1);
    EXPECT_EQ(events, (Events{"after:paused", "after:willRun", "after:paused"}));
}

TEST_F(MachineFixture, ASubscriptionMayOutliveTheMachine)
{
    Recorder window("window", events);
    Subscription listening = machine->Listen(window);
    Subscription filter =
        machine->AddBreakFilter(Machine::BreakStage::BeforeBuiltin, []() { return true; });
    machine.reset();
    listening.Reset(); // nothing left to take it off: must do nothing
    filter.Reset();
    EXPECT_TRUE(events.empty());
}

// --- the break filter ----------------------------------------------------------------------

TEST_F(MachineFixture, AFilterBeforeTheBuiltinOneCanSwallowAStop)
{
    Recorder listener("app", events);
    const Subscription listening = machine->Listen(listener);
    const Subscription before =
        machine->AddBreakFilter(Machine::BreakStage::BeforeBuiltin, [this]() {
            events.push_back("before");
            return true;
        });
    const Subscription after = machine->AddBreakFilter(Machine::BreakStage::AfterBuiltin, [this]() {
        events.push_back("after");
        return true;
    });

    EXPECT_TRUE(BreakIsSwallowed());
    // The first to say so ends it, and "swallowed" is news of the built-in filter alone.
    EXPECT_EQ(events, (Events{"before"}));
}

TEST_F(MachineFixture, FiltersAreAskedByStageThenInTheOrderTheyWereAdded)
{
    auto note = [this](const char* name) {
        return [this, name]() {
            events.push_back(name);
            return false;
        };
    };
    // Added out of stage order on purpose.
    const Subscription a = machine->AddBreakFilter(Machine::BreakStage::AfterBuiltin, note("a1"));
    const Subscription b = machine->AddBreakFilter(Machine::BreakStage::BeforeBuiltin, note("b1"));
    const Subscription c = machine->AddBreakFilter(Machine::BreakStage::AfterBuiltin, note("a2"));
    const Subscription d = machine->AddBreakFilter(Machine::BreakStage::BeforeBuiltin, note("b2"));

    // With nothing running the built-in filter has no watchpoint or DOS break to consume.
    EXPECT_FALSE(BreakIsSwallowed());
    EXPECT_EQ(events, (Events{"b1", "b2", "a1", "a2"}));
}

TEST_F(MachineFixture, ARemovedFilterIsNotAsked)
{
    Subscription filter =
        machine->AddBreakFilter(Machine::BreakStage::AfterBuiltin, []() { return true; });
    EXPECT_TRUE(BreakIsSwallowed());
    filter.Reset();
    EXPECT_FALSE(BreakIsSwallowed());
}

TEST_F(MachineFixture, WithNoFiltersAStopIsAStop)
{
    EXPECT_FALSE(BreakIsSwallowed());

    // A DOS breakpoint with no stopped CPU to judge it against does not swallow anything.
    std::string error;
    ASSERT_NE(machine->DosBreaks().Add(OpenRule(), error), 0) << error;
    EXPECT_FALSE(BreakIsSwallowed());
}

// --- turbo guards --------------------------------------------------------------------------

TEST_F(MachineFixture, AnyGuardCanRefuseTurbo)
{
    bool liveDrive = false;
    const Subscription allows = machine->AddTurboGuard([]() { return true; });
    Subscription refuses = machine->AddTurboGuard([&liveDrive]() { return !liveDrive; });

    machine->Run().ToggleTurbo();
    EXPECT_TRUE(machine->Run().IsTurbo());
    machine->Run().ToggleTurbo();
    ASSERT_FALSE(machine->Run().IsTurbo());

    liveDrive = true;
    machine->Run().ToggleTurbo();
    EXPECT_FALSE(machine->Run().IsTurbo());

    refuses.Reset(); // the guard goes with whoever added it
    machine->Run().ToggleTurbo();
    EXPECT_TRUE(machine->Run().IsTurbo());
}

// --- saved states --------------------------------------------------------------------------
// A save and a restore that go through are covered against the real core by
// headless_mcp_roundtrip, from both front ends.

TEST_F(MachineFixture, WithNothingRunningAStateIsNeitherSavedNorRestored)
{
    Recorder timeline("timeline", events);
    const Subscription listening = machine->Listen(timeline);
    bool asked = false;
    const Subscription caveat = machine->AddSaveStateCaveat([&asked]() {
        asked = true;
        return std::string("not the drive");
    });

    const auto saved = machine->SaveState("menu", false);
    EXPECT_FALSE(saved.ok);
    EXPECT_FALSE(saved.error.empty());
    EXPECT_TRUE(saved.warning.empty());
    EXPECT_FALSE(asked); // a caveat is about a state that was saved

    const auto restored = machine->LoadState("menu");
    EXPECT_FALSE(restored.ok);
    EXPECT_FALSE(restored.error.empty());
    // A restore that is refused disturbs nothing: nobody lets go of the machine for it.
    EXPECT_TRUE(events.empty());
    EXPECT_TRUE(machine->States().List().empty());
}

TEST_F(MachineFixture, AStateNameThatIsNotAFileNameIsRefused)
{
    EXPECT_FALSE(machine->SaveState("../evil", true).ok);
    EXPECT_FALSE(machine->LoadState("").ok);
}

TEST_F(MachineFixture, TheDocumentIsAskedForOnlyWhenAStateIsSavedOrRestored)
{
    int asked = 0;
    machine->SetDocumentPathSource([&asked]() {
        ++asked;
        return std::string("/disks/game.adf");
    });
    EXPECT_EQ(asked, 0);
    (void)machine->SaveState("menu", false);
    (void)machine->LoadState("menu");
    EXPECT_EQ(asked, 2);
}

// --- lifecycle -----------------------------------------------------------------------------

TEST_F(MachineFixture, StopWithNothingRunningClearsTheRunState)
{
    machine->Run().SetPaused(true);
    ASSERT_TRUE(machine->IsPaused());
    machine->Stop();
    EXPECT_FALSE(machine->IsPaused());
    EXPECT_FALSE(machine->Run().IsRunUntilFramePending());
    EXPECT_FALSE(machine->IsRunning());
}

TEST_F(MachineFixture, AMountProfileBootWithNoProfileIsRefused)
{
    Recorder listener("app", events);
    const Subscription listening = machine->Listen(listener);
    adm::core::BootRequest request;
    request.kind = adm::core::BootRequest::Kind::MountProfile;
    std::string error;
    EXPECT_FALSE(machine->Boot(request, error));
    EXPECT_FALSE(error.empty());
    // No machine came of it, so nobody is told of one.
    EXPECT_TRUE(events.empty());
    EXPECT_FALSE(machine->Emulator().IsCoreLoaded()); // refused before anything was loaded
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

    // save_state and load_state are the machine's own.
    ASSERT_TRUE(host.saveState && host.loadState);
    EXPECT_FALSE(host.saveState("menu", false).ok);
    EXPECT_FALSE(host.loadState("menu").ok);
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
    // Unset, which the state tools report as "unavailable".
    EXPECT_FALSE(host.saveState);
    EXPECT_FALSE(host.loadState);
}

} // namespace
