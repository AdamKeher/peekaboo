#include "core/DmaSlotCount.h"

#include <gtest/gtest.h>

#include <vector>

using namespace adm::core;

namespace {

// A 4-line frame of 8-slot lines in a 10-wide record: line 1 is all blitter, line 2 has the
// CPU in the even slots, and line 3 has a copper write in the long-line slot 8.
struct Grid
{
    static constexpr int W = 10;
    std::vector<int> t = std::vector<int>(W * 4, dmarec::None);
    Grid()
    {
        for (int h = 0; h < 8; ++h) {
            t[1 * W + h] = dmarec::Blitter;
            if (h % 2 == 0)
                t[2 * W + h] = dmarec::Cpu;
        }
        t[0 * W + 0] = dmarec::Refresh;
        t[3 * W + 8] = dmarec::Copper;
    }
    std::function<int(int, int)> Fn() const
    {
        return [this](int line, int h) { return t[line * W + h]; };
    }
};

RegLogEntry Write(uint16_t line, uint16_t clock, uint16_t reg, uint16_t value, const char* name)
{
    RegLogEntry e;
    e.line = line;
    e.clock = clock;
    e.reg = reg;
    e.value = value;
    e.name = name;
    return e;
}

} // namespace

TEST(DmaSlotCountTest, CountsOwnersOverTheWholeFrame)
{
    Grid g;
    std::vector<std::pair<int, DmaSlotTally>> perLine;
    const DmaSlotTally t = CountDmaSlots(g.Fn(), Grid::W, {0, 0}, {3, Grid::W}, 8, &perLine);
    EXPECT_EQ(t.refresh, 1u);
    EXPECT_EQ(t.blitter, 8u);
    EXPECT_EQ(t.cpu, 4u);
    EXPECT_EQ(t.copper, 1u); // the long-line slot counts because it was used
    // Idle: 7 on line 0, 4 on line 2, 8 on line 3; the unused slots past 8 are not slots.
    EXPECT_EQ(t.idle, 7u + 4u + 8u);
    EXPECT_EQ(t.Total(), 8u * 3 + 9u);
    ASSERT_EQ(perLine.size(), 4u);
    EXPECT_EQ(perLine[1].first, 1);
    EXPECT_EQ(perLine[1].second.blitter, 8u);
}

TEST(DmaSlotCountTest, RangeIsHalfOpenAndCrossesLines)
{
    Grid g;
    // From line 1 slot 6 to line 2 slot 3: blitter 6,7 then line 2 slots 0,1,2 (CPU at 0 and 2).
    const DmaSlotTally t = CountDmaSlots(g.Fn(), Grid::W, {1, 6}, {2, 3}, 8);
    EXPECT_EQ(t.blitter, 2u);
    EXPECT_EQ(t.cpu, 2u);
    EXPECT_EQ(t.idle, 1u);
    EXPECT_EQ(t.Total(), 5u);
}

TEST(DmaSlotCountTest, EmptyOrBackwardsRangeCountsNothing)
{
    Grid g;
    EXPECT_EQ(CountDmaSlots(g.Fn(), Grid::W, {2, 3}, {2, 3}, 8).Total(), 0u);
    EXPECT_EQ(CountDmaSlots(g.Fn(), Grid::W, {2, 3}, {1, 0}, 8).Total(), 0u);
}

// DBG-11: a negative line indexed the record |line| lines before its start. The lines before the
// frame are not in it, so the count starts at line 0.
TEST(DmaSlotCountTest, NegativeLineReadsNothingBeforeTheRecord)
{
    Grid g;
    bool before = false;
    const auto typeAt = [&](int line, int h) {
        if (line < 0) {
            before = true;
            return dmarec::None;
        }
        return g.Fn()(line, h);
    };
    const DmaSlotTally t = CountDmaSlots(typeAt, Grid::W, {-3, 0}, {2, 0}, 8);
    EXPECT_FALSE(before);
    // Lines 0 and 1, whole: what {0, 0} to {2, 0} counts.
    EXPECT_EQ(t.Total(), CountDmaSlots(g.Fn(), Grid::W, {0, 0}, {2, 0}, 8).Total());
    EXPECT_EQ(t.blitter, 8u);
    EXPECT_EQ(t.refresh, 1u);
}

TEST(DmaSlotCountTest, FindsRegisterMarksByNameOffsetValueAndOccurrence)
{
    const std::vector<RegLogEntry> log{
        Write(10, 4, 0x180, 0x0F00, "COLOR00"), Write(20, 8, 0x1FE, 0x0001, "NO-OP"),
        Write(30, 2, 0x180, 0x0000, "COLOR00"), Write(40, 6, 0x1FE, 0x0002, "NO-OP"),
        Write(50, 6, 0x180, 0x0F00, "COLOR00")};

    RegMark color;
    color.name = "color00";
    EXPECT_EQ(FindRegMark(log, color, {0, 0}, false), 0);
    color.nth = 2;
    EXPECT_EQ(FindRegMark(log, color, {0, 0}, false), 2);
    color.nth = 1;
    color.value = 0x0F00;
    EXPECT_EQ(FindRegMark(log, color, {10, 4}, true), 4); // strictly after the first one
    EXPECT_EQ(FindRegMark(log, color, {10, 4}, false), 0);

    RegMark noop;
    noop.offset = 0x1FE;
    noop.value = 2;
    EXPECT_EQ(FindRegMark(log, noop, {0, 0}, false), 3);
    noop.value = 3;
    EXPECT_EQ(FindRegMark(log, noop, {0, 0}, false), -1);
}
