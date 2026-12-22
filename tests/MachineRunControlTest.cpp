#include "core/AmigaEmulator.h"
#include "core/ArCommandInterpreter.h"
#include "core/ArHostWiring.h"
#include "core/ArMemoryAccess.h"
#include "core/BreakpointModel.h"
#include "core/MachineRunControl.h"
#include "core/McpToolHandler.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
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

// A session saved with no breakpoints gives a null sidecar; an old or damaged one may hold an
// array. Either clears the list and imports nothing, where j.value() used to throw.
TEST_F(BreakpointModelFixture, ASidecarThatIsNoObjectClearsTheList)
{
    for (const auto& sidecar : {nlohmann::json(), nlohmann::json::array({1, 2})}) {
        ASSERT_TRUE(model.AddBreakpointAt(0x00001000, "PC"));
        EXPECT_NO_THROW(model.ImportEntries(sidecar)) << sidecar.dump();
        EXPECT_TRUE(model.GetEntries().empty()) << sidecar.dump();
    }
}

// A hand-edited, older or foreign .peek (DBG-03): an entry with a wrongly typed field is skipped
// and the good entries around it still import, where value()/get<T>() threw out of the session
// restore and terminated the app.
TEST_F(BreakpointModelFixture, AnEntryWithAWronglyTypedFieldIsSkipped)
{
    const char* const bad[] = {
        R"(5)",
        R"({"address": 8192})",
        R"({"address": "00002000", "type": 3})",
        R"({"address": "00002000", "enabled": "yes"})",
        R"({"address": "00002000", "type": "Write", "size": "2"})",
        R"({"address": "00002000", "type": "Write", "source": 1})",
        R"({"address": "00002000", "type": "Write", "value": -1})",
        R"({"address": "00002000", "type": "Write", "maxHits": "x"})",
        R"({"address": "00002000", "type": "Write", "cond": {"ignore": ["a"]}})",
        R"({"address": "00002000", "type": "Write", "cond": {"addrMask": "x"}})",
        R"({"address": "00002000", "type": "Write", "cond": {"oldValue": null}})",
        R"({"address": "00002000", "type": "Write", "cond": {"accessSize": "4"}})",
        R"({"address": "00002000", "type": "Write", "cond": {"pc": 4294967296}})",
        R"({"address": "00002000", "condValue": "5"})",
        R"({"address": "00002000", "ignoreCount": true})",
        R"({"address": "00002000", "condReg": 0})",
    };
    for (const char* entry : bad) {
        const auto sidecar = nlohmann::json::parse(
            std::string(R"({"version": 2, "entries": [{"address": "00001000"}, )") + entry +
            R"(, {"address": "00003000", "type": "Write", "cond": {"ignore": [16, 32]}}]})");
        EXPECT_NO_THROW(model.ImportEntries(sidecar)) << entry;
        ASSERT_EQ(model.GetEntries().size(), 2u) << entry;
        EXPECT_EQ(model.GetEntries()[0].address, "00001000") << entry;
        EXPECT_EQ(model.GetEntries()[1].cond.ignoreAddrs, (std::vector<uint32_t>{16, 32})) << entry;
    }
}

// The settings beside the entries (DBG-03): a wrongly typed one is dropped on its own and the
// entries still import.
TEST_F(BreakpointModelFixture, AWronglyTypedSettingIsDroppedOnItsOwn)
{
    const char* const bad[] = {
        R"("exceptionMask": "x")",
        R"("beamVpos": "10", "beamHpos": 4)",
        R"("diskBreak": {"access": 0, "cyl": "x"})",
        R"("diskBreak": 5)",
        R"("kprintf": [{"text": 5}, {"text": "kept"}])",
        R"("kprintf": "x")",
    };
    for (const char* setting : bad) {
        const auto sidecar = nlohmann::json::parse(
            std::string(R"({"version": 2, "entries": [{"address": "00001000"}], )") + setting +
            "}");
        EXPECT_NO_THROW(model.ImportEntries(sidecar)) << setting;
        EXPECT_EQ(model.GetEntries().size(), 1u) << setting;
        EXPECT_EQ(model.GetExceptionMask(), 0u) << setting;
        EXPECT_EQ(model.GetBeamVpos(), -1) << setting;
        EXPECT_FALSE(model.GetDiskBreak().Armed()) << setting;
        EXPECT_LE(emulator->KprintfBreakpoints().Entries().size(), 1u) << setting;
    }
}

// DBG-A3: a stop a feature holds for itself (a catch's AddTask breakpoint, its ThisTask watch, the
// stop-on-entry trap) is kept apart from the user's entries. The user's breakpoint at the same
// address is not a duplicate of it, and nothing that takes an address, a slot, a row or the whole
// list - BD, MCP's replace, MDA, BDA, a session load - reaches it.
TEST_F(BreakpointModelFixture, AFeaturesOwnBreakpointIsApartFromTheUsers)
{
    const int own = model.AddOwnedBreakpoint(0x00FC1000, "CATCHTASK");
    ASSERT_NE(own, 0);
    EXPECT_TRUE(model.GetEntries().empty());
    EXPECT_TRUE(model.ListPcBreakpoints().empty());
    EXPECT_FALSE(model.IsBreakpointAt(0x00FC1000));
    ASSERT_EQ(model.GetOwnedStops().size(), 1u);
    EXPECT_EQ(model.GetOwnedStops()[0].owner, "CATCHTASK");

    EXPECT_TRUE(model.AddBreakpointAt(0x00FC1000, "PC")) << "not a duplicate of the catch's";
    EXPECT_TRUE(model.UserBreakpointAt(0x00FC1000));
    EXPECT_NE(model.GetEntries()[0].bpSlot, model.GetOwnedStops()[0].bpSlot);
    EXPECT_TRUE(model.RemoveEntryAt(0x00FC1000, "PC")); // BD, MCP add_breakpoint's replace
    EXPECT_FALSE(model.RemoveEntryAt(0x00FC1000, "PC"));
    EXPECT_EQ(model.GetOwnedStops().size(), 1u);

    ASSERT_TRUE(model.AddBreakpointAt(0x00FC1000, "PC"));
    model.ClearAllByType("");
    model.ImportEntries(nlohmann::json::parse(R"({"version": 2, "entries": []})"));
    EXPECT_TRUE(model.GetEntries().empty());
    EXPECT_EQ(model.GetOwnedStops().size(), 1u);
    EXPECT_FALSE(model.ExportEntries().dump().find("FC1000") != std::string::npos);

    EXPECT_TRUE(model.RemoveOwnedStop(own));
    EXPECT_FALSE(model.RemoveOwnedStop(own));
    EXPECT_TRUE(model.GetOwnedStops().empty());
}

TEST_F(BreakpointModelFixture, AFeaturesOwnWatchIsApartFromTheUsers)
{
    adm::core::WatchpointSpec spec;
    spec.addr = 0x00000116;
    spec.len = 2;
    spec.write = true;
    spec.valueEnabled = true;
    spec.value = 0x1234;
    std::string error;
    const int own = model.AddOwnedWatchpoint(spec, "CATCHTASK", error);
    ASSERT_NE(own, 0) << error;
    EXPECT_TRUE(model.ListWatchpoints().empty());
    const int ownSlot = model.GetOwnedStops()[0].slot;
    ASSERT_GE(ownSlot, 0);

    spec.valueEnabled = false;
    const int userSlot = model.AddWatchpoint(spec, error);
    ASSERT_GE(userSlot, 0) << "not a duplicate of the catch's: " << error;
    EXPECT_NE(userSlot, ownSlot);
    EXPECT_FALSE(model.RemoveWatchpointSlot(ownSlot)) << "a slot names the user's watches only";
    EXPECT_TRUE(model.UserWatchCovers(0x00000116, 2, 2));
    EXPECT_FALSE(model.UserWatchCovers(0x00000116, 2, 1)) << "the user's watch is write-only";
    EXPECT_FALSE(model.UserWatchCovers(0x00000118, 2, 2));

    adm::core::ArHost host;
    adm::core::WireArBreakpointHooks(host, &model, [this]() { return emulator.get(); });
    host.clearAllWatchpoints(); // MDA
    EXPECT_TRUE(model.ListWatchpoints().empty());
    EXPECT_FALSE(model.UserWatchCovers(0x00000116, 2, 2));
    ASSERT_EQ(model.GetOwnedStops().size(), 1u);
    EXPECT_EQ(model.GetOwnedStops()[0].slot, ownSlot);
    EXPECT_TRUE(model.RemoveOwnedStop(own));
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

// DBG-07: MDA removes every watchpoint - an exec-access one (MS ... X, MS ... RWX) too, which
// it used to leave armed and listed - and leaves the PC breakpoints.
TEST_F(BreakpointModelFixture, MdaClearsEveryKindOfWatchpoint)
{
    adm::core::ArHost host;
    adm::core::WireArBreakpointHooks(host, &model, [this]() { return emulator.get(); });
    adm::core::ArMemoryAccess memory;
    adm::core::ArCommandInterpreter console(&memory, std::move(host));
    std::string out;
    console.emitLine = [&out](const adm::core::ArLine& line) { out += line.text + "\n"; };
    console.ExecuteLine("MS 4000 RWX");
    console.ExecuteLine("MS 5000 X");
    console.ExecuteLine("MS 6000 RW");
    console.ExecuteLine("MS 6100 W");
    ASSERT_TRUE(model.AddBreakpointAt(0x00007000, "PC"));
    ASSERT_EQ(model.ListWatchpoints().size(), 4u) << out;

    console.ExecuteLine("MDA");
    out.clear();
    console.ExecuteLine("MW");
    EXPECT_NE(out.find("No memory watchpoints set."), std::string::npos) << out;
    EXPECT_TRUE(model.ListWatchpoints().empty());
    EXPECT_TRUE(model.IsBreakpointAt(0x00007000)) << "MDA leaves the PC breakpoints";
}

// DBG-18: a condition operator the core does not know (=>, =, <>) used to be stored as given and
// reach the core as "no condition": a breakpoint listed as conditional that stopped on every
// pass. The model refuses it, from MCP's add_breakpoint and the console alike, and a session
// file's entry with one is not imported.
TEST_F(BreakpointModelFixture, AddSmartRejectsNoneOperator)
{
    EXPECT_FALSE(
        model.AddSmartBreakpointAt(0x00004000, true, "D0", "=>", 5, 0xFFFFFFFFu, 0, false));
    EXPECT_NE(model.LastAddError().find("'=>' is not a condition operator"), std::string::npos)
        << model.LastAddError();
    EXPECT_TRUE(model.GetEntries().empty());
    EXPECT_FALSE(model.AddSmartBreakpointAt(0x00004000, true, "D0", "=", 5, 0xFFFFFFFFu, 0, false));
    EXPECT_TRUE(model.GetEntries().empty());

    EXPECT_TRUE(model.AddSmartBreakpointAt(0x00004000, true, "D0", "", 5, 0xFFFFFFFFu, 0, false));
    ASSERT_EQ(model.GetEntries().size(), 1u);
    EXPECT_EQ(model.GetEntries()[0].condOper, "==") << "none given is ==";
    EXPECT_TRUE(model.AddSmartBreakpointAt(0x00004100, true, "D0", "<=", 5, 0xFFFFFFFFu, 0, false));
    EXPECT_TRUE(model.AddSmartBreakpointAt(0x00004200, false, "", "??", 0, 0xFFFFFFFFu, 2, false))
        << "no condition: the operator is not read";

    model.ImportEntries(nlohmann::json::parse(R"({"version": 2, "entries": [
        {"address": "00005000", "type": "PC", "condEnabled": true, "condReg": "D0",
         "condOper": "=>", "condValue": 5},
        {"address": "00005100", "type": "PC", "condEnabled": true, "condReg": "D0",
         "condOper": "!=", "condValue": 5}]})"));
    ASSERT_EQ(model.GetEntries().size(), 1u);
    EXPECT_EQ(model.GetEntries()[0].address, "00005100");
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
