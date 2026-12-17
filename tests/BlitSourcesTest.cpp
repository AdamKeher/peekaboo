#include <gtest/gtest.h>

#include <vector>

#include "../src/core/BlitDestImage.h"
#include "../src/core/BlitSources.h"

using namespace adm::core;
using adm::AmigaEmulator;

namespace {

constexpr int kHpos = 228;
constexpr int kVpos = 8;

BlitRecord BlitAt(uint32_t lRef)
{
    BlitRecord rec{};
    rec.lRef = lRef;
    rec.startCycle = lRef;
    return rec;
}

// One blitter slot: channel 0-3 (A, B, C, D), optionally with the fill/line flag bits on top,
// as blitter.c's record_dma_blit() stores them.
void PutBlitterSlot(std::vector<AmigaEmulator::DmaSlotRecord>& recs, int line, int cc, int channel,
                    uint32_t addr, uint16_t val, uint16_t flags = 0)
{
    auto& r = recs[static_cast<size_t>(line) * kHpos + cc];
    r.type = AmigaEmulator::kDmaRecordBlitter;
    r.extra = static_cast<uint16_t>(channel | flags);
    r.addr = addr;
    r.dat = val;
}

} // namespace

TEST(BlitSources, EachBlitOwnsTheSlotsUpToTheNextBlitsStart)
{
    std::vector<AmigaEmulator::DmaSlotRecord> recs(static_cast<size_t>(kHpos) * kVpos);
    // Line 0, cc 5 is before the first blit: the tail of one begun in the previous frame.
    PutBlitterSlot(recs, 0, 5, 2, 0x5000, 0x1111);
    PutBlitterSlot(recs, 0, 110, 0, 0x1000, 0xAAAA);       // blit 0 (lRef 110): A
    PutBlitterSlot(recs, 0, 112, 1, 0x2000, 0xBBBB, 0x10); // blit 0: B, fill mode
    PutBlitterSlot(recs, 4, 50, 3, 0x3000, 0xDDDD);        // blit 0 (lRef 962): D
    PutBlitterSlot(recs, 5, 10, 2, 0x4000, 0xCCCC, 0x20);  // blit 1 (lRef 1150): C, line mode
    recs[static_cast<size_t>(5) * kHpos + 11].type = AmigaEmulator::kDmaRecordCopper; // not ours

    const std::vector<BlitRecord> blits = {BlitAt(100), BlitAt(1000)};
    const auto out = CollectBlitChannelWords(blits, recs.data(), kHpos, kVpos, 228);
    ASSERT_EQ(out.size(), 2u);

    ASSERT_EQ(out[0].a.size(), 1u);
    EXPECT_EQ(out[0].a[0].addr, 0x1000u);
    EXPECT_EQ(out[0].a[0].val, 0xAAAA);
    ASSERT_EQ(out[0].b.size(), 1u);
    EXPECT_EQ(out[0].b[0].val, 0xBBBB);
    EXPECT_TRUE(out[0].c.empty()); // the line-0 cc-5 slot predates blit 0
    ASSERT_EQ(out[0].d.size(), 1u);
    EXPECT_EQ(out[0].d[0].addr, 0x3000u);

    EXPECT_TRUE(out[1].a.empty());
    ASSERT_EQ(out[1].c.size(), 1u);
    EXPECT_EQ(out[1].c[0].addr, 0x4000u);
    EXPECT_EQ(&out[1].Channel('C'), &out[1].c);
    EXPECT_EQ(&out[1].Channel('x'), &out[1].d);
}

TEST(BlitSources, NoBlitsOrNoRecordGivesEmptyEntries)
{
    std::vector<AmigaEmulator::DmaSlotRecord> recs(static_cast<size_t>(kHpos) * kVpos);
    PutBlitterSlot(recs, 1, 1, 0, 0x1000, 0xFFFF);
    EXPECT_TRUE(CollectBlitChannelWords({}, recs.data(), kHpos, kVpos, 228).empty());

    const auto none = CollectBlitChannelWords({BlitAt(0)}, nullptr, kHpos, kVpos, 228);
    ASSERT_EQ(none.size(), 1u);
    EXPECT_TRUE(none[0].Empty());
}

TEST(BlitSources, ASourceLaysOutWithItsOwnModulo)
{
    // A 1-word-wide blit reading A from a 3-word-wide bitmap (BLTAMOD 4) into a packed D
    // (BLTDMOD 0). A's rows are 6 bytes apart, D's 2.
    BlitRecord rec{};
    rec.wordsPerRow = 1;
    rec.rows = 2;
    rec.raw.bltamod = 4;
    rec.raw.bltdmod = 0;
    const std::vector<AmigaEmulator::BlitWord> a = {{0x1000, 0xFFFF, 0}, {0x1006, 0x8000, 0}};

    const BlitDestImage img = BuildBlitChannelImage(rec, 'A', a.data(), a.size());
    ASSERT_TRUE(img.valid);
    EXPECT_EQ(img.width, 16);
    EXPECT_EQ(img.height, 2);
    EXPECT_EQ(img.rowStride, 6u);
    EXPECT_EQ(img.pixels[0], BlitDestImage::kSet);
    EXPECT_EQ(img.pixels[16], BlitDestImage::kSet);   // row 1, pixel 0
    EXPECT_EQ(img.pixels[17], BlitDestImage::kClear); // row 1, pixel 1
    EXPECT_EQ(BlitChannelModulo(rec, 'A'), 4);
    EXPECT_EQ(BlitChannelModulo(rec, 'D'), 0);

    // Read with D's modulo the same words would be 3 rows apart - a different picture.
    const BlitDestImage asD = BuildBlitChannelImage(rec, 'D', a.data(), a.size());
    ASSERT_TRUE(asD.valid);
    EXPECT_EQ(asD.height, 4);
}
