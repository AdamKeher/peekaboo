#include <gtest/gtest.h>

#include "../src/core/BlitMemoryMapper.h"

using namespace adm::core;

namespace {

// 320-bit-wide grid (40 bytes/row), 256 rows tall, single column visible (texW just over one
// column). Memory starts at 0x10000 so address math is easy to follow.
MemoryGridLayout MakeGrid(uint32_t start = 0x10000)
{
    MemoryGridLayout g;
    g.startAddress = start;
    g.colW = 320; // 40 bytes/row
    g.texW = 360; // one column (colStride 321) fits
    g.texH = 256;
    return g;
}

BlitRecord MakeBlit(uint32_t dst, uint16_t rows, uint16_t words)
{
    BlitRecord r{};
    r.useD = true;
    r.rows = rows;
    r.wordsPerRow = words;
    r.raw.bltdpt = dst;
    return r;
}

int CountChannel(const std::vector<BlitMemRect>& v, BlitMemChannel ch)
{
    int n = 0;
    for (const auto& r : v)
        if (r.channel == ch)
            ++n;
    return n;
}

} // namespace

TEST(BlitMemoryMapper, DestRunFittingInOneRowIsOneRect)
{
    auto g = MakeGrid();
    // 4 rows × 2 words (4 bytes/row) at byte offset 6 of row 3: 0x10000 + 3*40 + 6
    auto blit = MakeBlit(0x10000 + 3 * 40 + 6, /*rows=*/4, /*words=*/2);
    auto rects = MapBlitToMemoryGrid(blit, g);

    ASSERT_EQ(CountChannel(rects, BlitMemChannel::Dest), 4); // one rect per blit row
    const auto& r0 = rects.front();
    EXPECT_EQ(r0.channel, BlitMemChannel::Dest);
    EXPECT_EQ(r0.y0, 3);
    EXPECT_EQ(r0.y1, 4);
    EXPECT_EQ(r0.x0, 6 * 8);       // byteInRow 6 → pixel 48
    EXPECT_EQ(r0.x1, (6 + 4) * 8); // 4 bytes wide
    // This blit's 4-byte row stride is contiguous in linear memory, so the next blit row
    // continues along the same grid row (the map shows raw memory, not screen geometry).
    EXPECT_EQ(rects[1].y0, 3);
    EXPECT_EQ(rects[1].x0, (6 + 4) * 8); // 80
}

TEST(BlitMemoryMapper, RunWrappingRowBoundarySplitsIntoTwoRects)
{
    auto g = MakeGrid();
    // Start near the end of a row so the 8-byte run spills onto the next grid row.
    // byteInRow 38, run 8 bytes → 2 bytes on row 0, 6 bytes wrap to row 1.
    auto blit = MakeBlit(0x10000 + 38, /*rows=*/1, /*words=*/4);
    auto rects = MapBlitToMemoryGrid(blit, g);

    ASSERT_EQ(rects.size(), 2u);
    EXPECT_EQ(rects[0].y0, 0);
    EXPECT_EQ(rects[0].x0, 38 * 8);
    EXPECT_EQ(rects[0].x1, 40 * 8); // clipped at row end (40 bytes)
    EXPECT_EQ(rects[1].y0, 1);
    EXPECT_EQ(rects[1].x0, 0);
    EXPECT_EQ(rects[1].x1, 6 * 8);
}

TEST(BlitMemoryMapper, EmitsSourceChannelsWithDistinctTags)
{
    auto g = MakeGrid();
    auto blit = MakeBlit(0x10000 + 100, /*rows=*/2, /*words=*/1);
    blit.useA = true;
    blit.raw.bltapt = 0x10000 + 500;
    blit.useC = true;
    blit.raw.bltcpt = 0x10000 + 900;

    auto rects = MapBlitToMemoryGrid(blit, g);
    EXPECT_EQ(CountChannel(rects, BlitMemChannel::SourceA), 2);
    EXPECT_EQ(CountChannel(rects, BlitMemChannel::Dest), 2);
    EXPECT_EQ(CountChannel(rects, BlitMemChannel::SourceC), 2);
    EXPECT_EQ(CountChannel(rects, BlitMemChannel::SourceB), 0); // B not used
}

TEST(BlitMemoryMapper, AddressesOutsideViewProduceNoRects)
{
    auto g = MakeGrid(0x10000);
    // Destination is below the visible window's start address.
    auto blit = MakeBlit(0x8000, /*rows=*/4, /*words=*/2);
    EXPECT_TRUE(MapBlitToMemoryGrid(blit, g).empty());
}

TEST(BlitMemoryMapper, DescendingModeNormalizesToLowestAddress)
{
    auto g = MakeGrid();
    const uint16_t rows = 4, words = 2;
    const uint32_t startAddr = 0x10000 + 3 * 40 + 6;
    const uint32_t rowStep = words * 2u; // modulo 0
    const uint32_t endAddr = startAddr + (rows - 1) * rowStep + (words * 2u - 2u);

    auto blit = MakeBlit(endAddr, rows, words);
    blit.raw.bltcon1 = 0x0002; // DESC
    auto rects = MapBlitToMemoryGrid(blit, g);

    ASSERT_FALSE(rects.empty());
    // Same lowest-address row 3 as the ascending case.
    EXPECT_EQ(rects.front().y0, 3);
    EXPECT_EQ(rects.front().x0, 6 * 8);
}

TEST(BlitMemoryMapper, NegativeModuloStepsBackARow)
{
    // A one-word column blitted bottom-up through an ascending blit: each row's 2 bytes plus a
    // modulo of -42 ($FFD6) lands one 40-byte row higher. Read unsigned, the modulo would put
    // every row after the first ~64 KB away, outside the view.
    auto g = MakeGrid();
    auto blit = MakeBlit(0x10000 + 10 * 40 + 4, /*rows=*/4, /*words=*/1);
    blit.raw.bltdmod = 0xFFD6;
    auto rects = MapBlitToMemoryGrid(blit, g);

    ASSERT_EQ(rects.size(), 4u);
    for (int r = 0; r < 4; ++r) {
        EXPECT_EQ(rects[r].y0, 10 - r);
        EXPECT_EQ(rects[r].x0, 4 * 8);
    }
}

TEST(BlitMemoryMapper, ModuloIgnoresBitZero)
{
    // The hardware ignores bit 0 of BLTxMOD, so $001D steps like $001C.
    auto g = MakeGrid();
    auto blit = MakeBlit(0x10000, /*rows=*/2, /*words=*/6);
    blit.raw.bltdmod = 0x001D; // 12 + 28 = 40, one grid row; $001C would be the same
    auto rects = MapBlitToMemoryGrid(blit, g);

    ASSERT_EQ(rects.size(), 2u);
    EXPECT_EQ(rects[1].y0, 1);
    EXPECT_EQ(rects[1].x0, 0); // read with bit 0, the row would start a byte in
}

TEST(BlitMemoryMapper, DescendingModeWithNegativeModulo)
{
    // DESC with a negative modulo: the pointer starts at the last word of the last row in
    // memory order, so the block's lowest address is that minus (rows-1) row steps.
    auto g = MakeGrid();
    const uint16_t rows = 3, words = 2;
    const uint16_t mod = 0xFFFC; // -4: rows overlap, each starting 0 bytes after the last
    const uint32_t lowest = 0x10000 + 5 * 40;
    const uint32_t rowStep = BlitRowStep(words, mod);
    EXPECT_EQ(rowStep, 0u);
    auto blit = MakeBlit(lowest + (rows - 1) * rowStep + (words * 2u - 2u), rows, words);
    blit.raw.bltcon1 = 0x0002;
    blit.raw.bltdmod = mod;
    auto rects = MapBlitToMemoryGrid(blit, g);

    ASSERT_EQ(rects.size(), 3u);
    for (const auto& r : rects) {
        EXPECT_EQ(r.y0, 5);
        EXPECT_EQ(r.x0, 0);
    }
}

TEST(BlitRowStep, SignedModulo)
{
    EXPECT_EQ(BlitRowStep(20, 0x0000), 40u);
    EXPECT_EQ(BlitRowStep(20, 0x0028), 80u);
    EXPECT_EQ(static_cast<int32_t>(BlitRowStep(20, 0xFFB0)), -40);
    EXPECT_EQ(BlitRowStep(20, 0xFFD9), BlitRowStep(20, 0xFFD8));
}

TEST(BlitMemoryMapper, LineDrawMapsOnlyCAndD)
{
    // BLTCON0 $0BCA sets USEA, USEC and USED, but in line mode A holds the error term.
    auto g = MakeGrid();
    auto blit = MakeBlit(0x10000 + 2 * 40, /*rows=*/4, /*words=*/2);
    blit.lineMode = true;
    blit.useA = true;
    blit.useC = true;
    blit.raw.bltapt = 0x10000 + 8 * 40; // would be in view, were it an address
    blit.raw.bltcpt = blit.raw.bltdpt;
    auto rects = MapBlitToMemoryGrid(blit, g);

    EXPECT_EQ(CountChannel(rects, BlitMemChannel::SourceA), 0);
    EXPECT_GT(CountChannel(rects, BlitMemChannel::SourceC), 0);
    EXPECT_GT(CountChannel(rects, BlitMemChannel::Dest), 0);
}
