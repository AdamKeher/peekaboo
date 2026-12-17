#include "core/AmigaEmulator.h"
#include "core/BreakpointModel.h"
#include "core/MachineRunControl.h"
#include "core/McpToolHandler.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

// The run control and the breakpoint model the application's emulator and Breakpoints windows
// share with peekaboo-headless, without a core: the hooks each host hangs its own behaviour on,
// and the bookkeeping that must not depend on a running machine. The running paths are covered
// end to end by headless_mcp_roundtrip and by the emulator tests.
namespace {

using adm::core::BreakpointModel;
using adm::core::MachineRunControl;

struct RunControlFixture : ::testing::Test
{
    // AmigaEmulator is several MB; never on the stack.
    std::unique_ptr<adm::AmigaEmulator> emulator = std::make_unique<adm::AmigaEmulator>();
    MachineRunControl run{emulator.get()};
    std::vector<std::string> events;

    void SetUp() override
    {
        run.onWillRun = [this]() { events.push_back("willRun"); };
        run.onPaused = [this]() { events.push_back("paused"); };
    }
};

TEST_F(RunControlFixture, NoCoreIsNotRunning)
{
    EXPECT_FALSE(run.IsRunning());
    EXPECT_FALSE(run.IsPaused());
    EXPECT_FALSE(run.IsTurbo());
    EXPECT_FALSE(run.IsRunUntilFramePending());
}

TEST_F(RunControlFixture, TogglePauseReportsBothDirections)
{
    run.TogglePause();
    EXPECT_TRUE(run.IsPaused());
    run.TogglePause();
    EXPECT_FALSE(run.IsPaused());
    EXPECT_EQ(events, (std::vector<std::string>{"paused", "willRun"}));
}

TEST_F(RunControlFixture, SetPausedToTheSameStateDoesNothing)
{
    run.SetPaused(false);
    EXPECT_TRUE(events.empty());
    run.SetPaused(true);
    run.SetPaused(true);
    EXPECT_EQ(events, (std::vector<std::string>{"paused"}));
}

TEST_F(RunControlFixture, ClearPauseIsSilent)
{
    run.SetPaused(true);
    events.clear();
    run.ClearPause();
    EXPECT_FALSE(run.IsPaused());
    EXPECT_TRUE(events.empty());
}

TEST_F(RunControlFixture, StepsNeedARunningMachine)
{
    run.SetPaused(true);
    events.clear();
    run.StepFrame();
    run.EndFrame();
    run.StepInstruction();
    EXPECT_FALSE(run.StepOver());
    EXPECT_FALSE(run.ResumeForStep());
    EXPECT_FALSE(run.RunUntilFrame(100, true));
    EXPECT_FALSE(run.Step());
    EXPECT_TRUE(events.empty());
    EXPECT_FALSE(run.IsTurbo()); // RunUntilFrame refused before touching turbo
}

TEST_F(RunControlFixture, TurboSetsTheSpeedAndMutes)
{
    run.ToggleTurbo();
    EXPECT_TRUE(run.IsTurbo());
    EXPECT_DOUBLE_EQ(emulator->GetSpeedMultiplier(), MachineRunControl::kTurboSpeed);
    EXPECT_TRUE(emulator->IsMuted());
    run.ToggleTurbo();
    EXPECT_FALSE(run.IsTurbo());
    EXPECT_DOUBLE_EQ(emulator->GetSpeedMultiplier(), 1.0);
    EXPECT_FALSE(emulator->IsMuted());
}

TEST_F(RunControlFixture, TheUsersMuteOutlastsTurbo)
{
    run.isUserMuted = []() { return true; };
    run.ToggleTurbo();
    run.ToggleTurbo();
    EXPECT_TRUE(emulator->IsMuted());
}

TEST_F(RunControlFixture, CanEnterTurboRefusesOnlyTurningItOn)
{
    bool allowed = false;
    run.canEnterTurbo = [&allowed]() { return allowed; };
    run.ToggleTurbo();
    EXPECT_FALSE(run.IsTurbo());
    run.SetTurbo(true);
    EXPECT_FALSE(run.IsTurbo());

    allowed = true;
    run.ToggleTurbo();
    EXPECT_TRUE(run.IsTurbo());
    allowed = false; // e.g. a live drive attached meanwhile: turbo can still be turned off
    run.ToggleTurbo();
    EXPECT_FALSE(run.IsTurbo());
}

TEST(RunControlHostHooks, WiredToNothingEveryHookIsSafe)
{
    adm::core::McpHost host;
    adm::core::WireRunControlHostHooks(host, nullptr);
    EXPECT_FALSE(host.isRunning());
    EXPECT_FALSE(host.isPaused());
    host.pause();
    host.resume();
    host.stepInto();
    EXPECT_FALSE(host.stepOver());
    EXPECT_FALSE(host.runUntilFrame(10, false));
    std::string message;
    EXPECT_FALSE(host.freezeCartridge(message));
    EXPECT_FALSE(message.empty());
}

TEST_F(RunControlFixture, NoCartridgeToFreezeWithoutAMachine)
{
    std::string message;
    EXPECT_FALSE(run.FreezeCartridge(message));
    EXPECT_EQ(message, "no machine is running");
}

TEST_F(RunControlFixture, HostPauseLeavesAStoppedMachineAlone)
{
    adm::core::McpHost host;
    adm::core::WireRunControlHostHooks(host, &run);
    host.pause();
    EXPECT_FALSE(run.IsPaused()); // nothing is running, so there is nothing to pause
}

// The model with a window that keeps a selection over its entries, as BreakpointsView does.
class SelectingModel : public BreakpointModel
{
public:
    explicit SelectingModel(adm::core::MachineRunControl* run) : BreakpointModel(run)
    {
        SetOnEntriesChanged([this](EntriesChange change) {
            if (change == EntriesChange::Cleared)
                ++cleared;
            else if (change == EntriesChange::Removed)
                ++removed;
        });
    }
    int cleared = 0;
    int removed = 0;
};

struct BreakpointModelFixture : RunControlFixture
{
    SelectingModel model{&run};
};

TEST_F(BreakpointModelFixture, EntriesAddedWhileStoppedWaitForTheMachine)
{
    EXPECT_TRUE(model.AddBreakpointAt(0x00FC0D14, "PC"));
    EXPECT_FALSE(model.AddBreakpointAt(0x00FC0D14, "PC")); // one PC entry per address
    EXPECT_TRUE(model.AddBreakpointAt(0x00DFF180, "Write"));
    ASSERT_EQ(model.GetEntries().size(), 2u);
    EXPECT_TRUE(model.IsBreakpointAt(0x00FC0D14));

    const auto pcs = model.ListPcBreakpoints();
    ASSERT_EQ(pcs.size(), 1u);
    EXPECT_EQ(pcs[0].addr, 0x00FC0D14u);
    ASSERT_EQ(model.ListWatchpoints().size(), 1u);

    EXPECT_TRUE(model.RemoveEntryAt(0x00FC0D14, "PC"));
    EXPECT_FALSE(model.IsBreakpointAt(0x00FC0D14));
    EXPECT_EQ(model.removed, 1);
    model.ClearAllByType("");
    EXPECT_TRUE(model.GetEntries().empty());
    EXPECT_EQ(model.cleared, 1);
}

TEST_F(BreakpointModelFixture, ExportImportRoundTrips)
{
    ASSERT_TRUE(model.AddSmartBreakpointAt(0x00001000, true, "D0", "==", 5, 0xFF, 2, true));
    ASSERT_TRUE(model.AddBreakpointAt(0x00002000, "R+W", 4, "ALL"));
    const auto exported = model.ExportEntries();

    SelectingModel other(&run);
    other.ImportEntries(exported);
    ASSERT_EQ(other.GetEntries().size(), 2u);
    const auto pcs = other.ListPcBreakpoints();
    ASSERT_EQ(pcs.size(), 1u);
    EXPECT_TRUE(pcs[0].condEnabled);
    EXPECT_EQ(pcs[0].condReg, "D0");
    EXPECT_EQ(pcs[0].ignoreCount, 2);
    EXPECT_TRUE(pcs[0].oneShot);
    EXPECT_EQ(other.ExportEntries(), exported);
}

TEST_F(BreakpointModelFixture, TickWithNoMachineDoesNotReinject)
{
    ASSERT_TRUE(model.AddBreakpointAt(0x00001000, "PC"));
    model.MarkNeedsRefresh();
    model.Tick(); // no machine: nothing to pull, nothing to re-inject, the entry stays
    EXPECT_EQ(model.GetEntries().size(), 1u);
}

TEST_F(BreakpointModelFixture, BreakpointHostHooksDriveTheModel)
{
    adm::core::McpHost host;
    adm::core::WireBreakpointHostHooks(host, &model);
    adm::core::WireWatchpointHostHooks(host, &model);
    EXPECT_TRUE(host.addBreakpoint(0x00003000));
    ASSERT_EQ(host.listBreakpoints().size(), 1u);
    std::string error;
    adm::core::WatchpointSpec spec;
    spec.addr = 0x00DFF09C;
    spec.len = 2;
    spec.write = true;
    spec.logOnly = true;
    EXPECT_GE(host.addWatchpointFull(spec, error), 0) << error;
    ASSERT_EQ(host.listWatchpointsFull().size(), 1u);
    EXPECT_TRUE(host.listWatchpointsFull()[0].logOnly);
    EXPECT_TRUE(host.removeBreakpoint(0x00003000));
    EXPECT_TRUE(host.listBreakpoints().empty());
}

TEST(BreakpointHostHooks, WiredToNothingEveryHookIsSafe)
{
    adm::core::McpHost host;
    adm::core::WireBreakpointHostHooks(host, nullptr);
    adm::core::WireWatchpointHostHooks(host, nullptr);
    EXPECT_FALSE(host.addBreakpoint(0x1000));
    EXPECT_TRUE(host.listBreakpoints().empty());
    std::string error;
    EXPECT_EQ(host.addWatchpointFull(adm::core::WatchpointSpec{}, error), -1);
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(host.listWatchpointsFull().empty());
}

} // namespace
