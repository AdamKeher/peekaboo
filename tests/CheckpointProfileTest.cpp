#include <gtest/gtest.h>

#include "core/CheckpointProfile.h"

using namespace adm::core;

namespace {

GuestDebugEvent Checkpoint(int index, uint64_t cycle, int vpos)
{
    GuestDebugEvent e;
    e.type = GuestDebugEventType::Checkpoint;
    e.index = index;
    e.cycle = cycle;
    e.vpos = vpos;
    return e;
}

GuestDebugEvent Counter(int index, uint32_t value)
{
    GuestDebugEvent e;
    e.type = GuestDebugEventType::Counter;
    e.index = index;
    e.value = value;
    return e;
}

} // namespace

// A checkpoint's time is the phase that starts at it: from its write to the next one.
TEST(CheckpointProfileTest, AWriteClosesThePreviousCheckpoint)
{
    CheckpointProfile p;
    p.OnEvent(Checkpoint(1, 1000, 40));
    p.OnEvent(Checkpoint(2, 1500, 42));
    p.OnEvent(Checkpoint(3, 1800, 44));
    const auto& t = p.Checkpoints();
    EXPECT_FALSE(p.Published());
    EXPECT_EQ(t[1].cycles.count, 1u);
    EXPECT_EQ(t[1].cycles.last, 500u);
    EXPECT_EQ(t[2].cycles.last, 300u);
    EXPECT_EQ(t[3].cycles.count, 0u); // still open
    EXPECT_TRUE(t[3].seen);
    EXPECT_EQ(t[2].line.last, 42u);
}

// 0 is the top of the loop: it closes nothing (the wait for the frame is nobody's phase)
// and publishes the table, so what is shown is whole loops.
TEST(CheckpointProfileTest, CheckpointZeroPublishesWholeLoops)
{
    CheckpointProfile p;
    uint64_t now = 0;
    for (int loop = 0; loop < 3; ++loop) {
        p.OnEvent(Checkpoint(0, now, 20));
        p.OnEvent(Checkpoint(1, now + 100, 21));
        p.OnEvent(Checkpoint(2, now + 100 + 1000 * (loop + 1), 30 + loop));
        now += 71000;
    }
    EXPECT_TRUE(p.Published());
    EXPECT_EQ(p.Loops(), 2u);
    const auto& t = p.Checkpoints();
    // Published at the third 0: two loops' worth.
    EXPECT_EQ(t[0].cycles.count, 2u);
    EXPECT_EQ(t[0].cycles.Average(), 100u);
    EXPECT_EQ(t[1].cycles.count, 2u);
    EXPECT_EQ(t[1].cycles.min, 1000u);
    EXPECT_EQ(t[1].cycles.max, 2000u);
    EXPECT_EQ(t[1].cycles.Average(), 1500u);
    // Checkpoint 2's phase ran into the next 0, which closes nothing.
    EXPECT_EQ(t[2].cycles.count, 0u);
    EXPECT_EQ(t[2].line.min, 30u);
    EXPECT_EQ(t[2].line.max, 31u);
}

TEST(CheckpointProfileTest, CountersKeepTheLastValueAndItsRange)
{
    CheckpointProfile p;
    p.OnEvent(Counter(5, 10));
    p.OnEvent(Counter(5, 3));
    p.OnEvent(Counter(5, 7));
    const CounterEntry& c = p.Counters()[5];
    EXPECT_TRUE(c.seen);
    EXPECT_EQ(c.value, 7u);
    EXPECT_EQ(c.min, 3u);
    EXPECT_EQ(c.max, 10u);
    EXPECT_EQ(c.writes, 3u);
    EXPECT_FALSE(p.Counters()[4].seen);
}

TEST(CheckpointProfileTest, ResetKeepsTheNames)
{
    CheckpointProfile p;
    p.SetName(false, 1, "draw");
    p.SetName(true, 0, "bobs");
    p.OnEvent(Checkpoint(0, 0, 20));
    p.OnEvent(Checkpoint(1, 100, 20));
    p.OnEvent(Checkpoint(0, 900, 20));
    p.OnEvent(Counter(0, 12));
    EXPECT_EQ(p.Checkpoints()[1].name, "draw");
    p.Reset();
    EXPECT_TRUE(p.Empty());
    EXPECT_FALSE(p.Published());
    EXPECT_FALSE(p.Checkpoints()[1].seen);
    EXPECT_EQ(p.Checkpoints()[1].name, "draw");
    EXPECT_EQ(p.Counters()[0].name, "bobs");
    EXPECT_EQ(CheckpointLabel(p.Checkpoints()[2], 2), "checkpoint 2");
    // After a reset the first checkpoint opens a phase again, rather than closing one that
    // began before it.
    p.OnEvent(Checkpoint(1, 5000, 20));
    EXPECT_EQ(p.Checkpoints()[1].cycles.count, 0u);
}

TEST(CheckpointProfileTest, IgnoresSlotsOutOfRangeAndOtherEvents)
{
    CheckpointProfile p;
    p.OnEvent(Checkpoint(64, 0, 0));
    p.OnEvent(Checkpoint(-1, 0, 0));
    GuestDebugEvent present;
    present.type = GuestDebugEventType::Present;
    p.OnEvent(present);
    EXPECT_TRUE(p.Empty());
}

TEST(CheckpointProfileTest, JsonListsWhatWasSeen)
{
    CheckpointProfile p;
    p.SetName(false, 1, "draw");
    p.OnEvent(Checkpoint(0, 0, 20));
    p.OnEvent(Checkpoint(1, 227, 25));
    p.OnEvent(Checkpoint(2, 227 + 2270, 26));
    p.OnEvent(Checkpoint(0, 71000, 20));
    p.OnEvent(Counter(3, 99));
    const nlohmann::json j = CheckpointProfileToJson(p);
    EXPECT_EQ(j["loops"], 1);
    EXPECT_EQ(j["published"], true);
    ASSERT_EQ(j["checkpoints"].size(), 3u);
    EXPECT_EQ(j["checkpoints"][1]["name"], "draw");
    EXPECT_EQ(j["checkpoints"][1]["cycles"]["last"], 2270);
    EXPECT_DOUBLE_EQ(j["checkpoints"][1]["lines"]["avg"].get<double>(), 10.0);
    EXPECT_EQ(j["checkpoints"][1]["writtenOnLine"]["last"], 25);
    EXPECT_TRUE(j["checkpoints"][2]["cycles"].is_null()); // ran into the 0
    ASSERT_EQ(j["counters"].size(), 1u);
    EXPECT_EQ(j["counters"][0]["name"], "counter 3");
    EXPECT_EQ(j["counters"][0]["value"], 99);
}
