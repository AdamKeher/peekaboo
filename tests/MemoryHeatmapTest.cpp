#include <gtest/gtest.h>

#include <vector>

#include "../src/core/MemoryHeatmap.h"

using namespace adm::core::heat;
using adm::AmigaEmulator;

namespace {

AmigaEmulator::DmaSlotRecord Slot(int type, uint16_t reg, uint32_t addr, uint16_t extra = 0)
{
    AmigaEmulator::DmaSlotRecord r{};
    r.type = static_cast<int16_t>(type);
    r.reg = reg;
    r.addr = addr;
    r.extra = extra;
    return r;
}

} // namespace

TEST(MemoryHeatmap, ClassifiesReadsAndWritesPerAgent)
{
    SlotAccess a;
    ASSERT_TRUE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordCpu, 0x1102, 0x100), a));
    EXPECT_TRUE(a.write);
    EXPECT_EQ(a.agent, AmigaEmulator::kDmaRecordCpu);
    ASSERT_TRUE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordCpu, 0x1002, 0x100), a));
    EXPECT_FALSE(a.write);

    ASSERT_TRUE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordBlitter, 0, 0x200, 3), a));
    EXPECT_TRUE(a.write); // D
    ASSERT_TRUE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordBlitter, 0, 0x200, 0x23), a));
    EXPECT_TRUE(a.write); // D in line mode
    ASSERT_TRUE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordBlitter, 0x74, 0x200, 0x10), a));
    EXPECT_FALSE(a.write); // A in fill mode

    ASSERT_TRUE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordDisk, 0x08, 0x300), a));
    EXPECT_TRUE(a.write); // DSKDATR: disk into memory
    ASSERT_TRUE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordDisk, 0x26, 0x300), a));
    EXPECT_FALSE(a.write);

    ASSERT_TRUE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordCopper, 0x8c, 0x400), a));
    EXPECT_FALSE(a.write);
    EXPECT_STREQ(AgentKey(a.agent), "copper");

    EXPECT_FALSE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordRefresh, 0x1fe, 0), a));
    EXPECT_FALSE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordNone, 0, 0), a));
    EXPECT_FALSE(ClassifySlot(Slot(AmigaEmulator::kDmaRecordConflict, 0, 0x100), a));
}

TEST(MemoryHeatmap, KeepsTheLastTouchPerWordAndAgesIt)
{
    MemoryHeat h;
    h.Reset(0x1000);
    EXPECT_EQ(h.ChipBytes(), 0x1000u);

    std::vector<AmigaEmulator::DmaSlotRecord> f1 = {
        Slot(AmigaEmulator::kDmaRecordBitplane, 0x110, 0x100),
        Slot(AmigaEmulator::kDmaRecordCpu, 0x1102, 0x202),
        Slot(AmigaEmulator::kDmaRecordCpu, 0x1102, 0x5000), // outside chip: ignored
    };
    EXPECT_EQ(h.AddFrame(f1.data(), 3, 1, 10, false), 2);
    std::vector<AmigaEmulator::DmaSlotRecord> f2 = {
        Slot(AmigaEmulator::kDmaRecordBlitter, 0, 0x101, 3), // same word as 0x100, odd byte
    };
    EXPECT_EQ(h.AddFrame(f2.data(), 1, 1, 13, false), 1);

    const auto* c = h.At(0x100);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->agent, AmigaEmulator::kDmaRecordBlitter);
    EXPECT_EQ(c->write, 1);
    EXPECT_EQ(MemoryHeat::Age(*c, h.LastFrame()), 0u);
    EXPECT_EQ(MemoryHeat::Age(*h.At(0x202), h.LastFrame()), 3u);
    EXPECT_EQ(MemoryHeat::Age(*h.At(0x400), h.LastFrame()), UINT32_MAX);
    EXPECT_EQ(h.At(0x1000), nullptr);

    // Writes-only ignores the read.
    std::vector<AmigaEmulator::DmaSlotRecord> f3 = {
        Slot(AmigaEmulator::kDmaRecordCopper, 0x8c, 0x202)};
    EXPECT_EQ(h.AddFrame(f3.data(), 1, 1, 14, true), 0);
    EXPECT_EQ(h.At(0x202)->agent, AmigaEmulator::kDmaRecordCpu);
}

TEST(MemoryHeatmap, BucketsAFrameByAddressAndAgent)
{
    std::vector<AmigaEmulator::DmaSlotRecord> recs = {
        Slot(AmigaEmulator::kDmaRecordBitplane, 0x110, 0x0010),
        Slot(AmigaEmulator::kDmaRecordBitplane, 0x110, 0x0012),
        Slot(AmigaEmulator::kDmaRecordBlitter, 0, 0x0420, 3),
        Slot(AmigaEmulator::kDmaRecordCopper, 0x8c, 0x0430),
        Slot(AmigaEmulator::kDmaRecordRefresh, 0x1fe, 0x0010), // not an access
        Slot(AmigaEmulator::kDmaRecordCpu, 0x1002, 0x9000),    // outside the range
    };
    const Summary s = BucketRecord(recs.data(), 3, 2, 0, 0x8000, 0x400);
    EXPECT_EQ(s.reads, 3u);
    EXPECT_EQ(s.writes, 1u);
    EXPECT_EQ(s.readsByAgent[AmigaEmulator::kDmaRecordBitplane], 2u);
    EXPECT_EQ(s.writesByAgent[AmigaEmulator::kDmaRecordBlitter], 1u);
    ASSERT_EQ(s.buckets.size(), 2u);
    EXPECT_EQ(s.buckets[0].addr, 0x0000u);
    EXPECT_EQ(s.buckets[0].reads, 2u);
    EXPECT_EQ(s.buckets[1].addr, 0x0400u);
    EXPECT_EQ(s.buckets[1].writes, 1u);
    EXPECT_EQ(s.buckets[1].byAgent[AmigaEmulator::kDmaRecordCopper], 1u);
}
