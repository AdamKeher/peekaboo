#include <gtest/gtest.h>

#include "../src/core/AmigaScreenMap.h"
#include "../src/core/BlitScreenMapper.h"

using namespace adm::core;

namespace {

// A simple 320x256 single-plane lores layout.
BitplaneLayout MakeLayout(uint32_t base = 0x10000)
{
    BitplaneLayout l;
    l.bplCount = 1;
    l.screenWidth = 320;
    l.screenHeight = 256;
    l.modulo1 = 0;
    l.modulo2 = 0;
    l.interleaved = false;
    l.bplBase[0] = base;
    l.ddfStartLoresPx = 112; // (0x38 & 0xFE) * 2
    l.diwVStart = 44;
    l.valid = true;
    return l;
}

BlitRecord MakeBlit(uint32_t dst, uint16_t rows, uint16_t words)
{
    BlitRecord r{};
    r.useD = true;
    r.rows = rows;
    r.wordsPerRow = words;
    r.raw.bltdpt = dst;
    r.raw.bltcon1 = 0;
    r.raw.bltdmod = 0;
    return r;
}

constexpr float kEps = 0.001f;

} // namespace

// ---- where a destination falls in the bitplane buffers ---------------------------------------

TEST(BlitDestPlacement, FrontBufferFindsRowAndColumn)
{
    // row 10, byte-column 4 within a 40-byte stride: 0x10000 + 10*40 + 4
    auto p = detail::FindDestPlacement(MakeBlit(0x10000 + 10 * 40 + 4, 8, 2), MakeLayout());
    ASSERT_TRUE(p.found);
    EXPECT_EQ(p.kind, BlitBufferKind::Front);
    EXPECT_EQ(p.plane, 0);
    EXPECT_EQ(p.row, 10);
    EXPECT_EQ(p.colByte, 4);
}

TEST(BlitDestPlacement, DescendingModeNormalizesToBufferStart)
{
    const uint16_t rows = 8, words = 2;
    const uint32_t startAddr = 0x10000 + 10 * 40 + 4;
    // bltdpt for a descending blit points at the end of the block.
    const uint32_t rowStep = words * 2u + 0u;
    const uint32_t endAddr = startAddr + (rows - 1) * rowStep + (words * 2u - 2u);

    auto blit = MakeBlit(endAddr, rows, words);
    blit.raw.bltcon1 = 0x0002; // DESC

    auto p = detail::FindDestPlacement(blit, MakeLayout());
    ASSERT_TRUE(p.found);
    EXPECT_EQ(p.kind, BlitBufferKind::Front);
    EXPECT_EQ(p.row, 10);
    EXPECT_EQ(p.colByte, 4);
}

TEST(BlitDestPlacement, ContiguousBackBufferDetected)
{
    const uint32_t span = 40u * 256u; // stride * height
    auto p = detail::FindDestPlacement(MakeBlit(0x10000 + span + 10 * 40 + 4, 8, 2), MakeLayout());
    ASSERT_TRUE(p.found);
    EXPECT_EQ(p.kind, BlitBufferKind::Back);
    // Same in-buffer position as the front-buffer case.
    EXPECT_EQ(p.row, 10);
    EXPECT_EQ(p.colByte, 4);
}

TEST(BlitDestPlacement, UnrelatedAddressDoesNotMatch)
{
    // Far above any plausible buffer span.
    EXPECT_FALSE(detail::FindDestPlacement(MakeBlit(0x80000, 8, 2), MakeLayout()).found);
}

TEST(BlitDestPlacement, ModuloGapColumnIsRejected)
{
    auto layout = MakeLayout();
    layout.modulo1 = 8; // stride becomes 48; bytes-per-row stays 40

    // colByte = 44 lands in the 40..47 modulo gap → not a visible column.
    EXPECT_FALSE(detail::FindDestPlacement(MakeBlit(0x10000 + 10 * 48 + 44, 8, 2), layout).found);
}

TEST(BlitDestPlacement, RejectsBlitWithoutDestinationChannel)
{
    auto blit = MakeBlit(0x10000 + 10 * 40 + 4, 8, 2);
    blit.useD = false;
    EXPECT_FALSE(detail::FindDestPlacement(blit, MakeLayout()).found);
}

// ---- the destination on a bitplane tile ------------------------------------------------------

TEST(BlitDestToPlane, FrontBufferMapsToPlaneLocalRect)
{
    auto layout = MakeLayout();
    // row 10, byte-column 4 → x = 32, width = 32 ; y = 10, height = 8 (plane-local, no border)
    auto blit = MakeBlit(0x10000 + 10 * 40 + 4, /*rows=*/8, /*words=*/2);
    auto box = MapBlitDestToPlane(blit, layout);

    ASSERT_TRUE(box.valid);
    EXPECT_EQ(box.kind, BlitBufferKind::Front);
    EXPECT_EQ(box.plane, 0);
    EXPECT_NEAR(box.u0, 32.0f / 320.0f, kEps);
    EXPECT_NEAR(box.u1, 64.0f / 320.0f, kEps);
    EXPECT_NEAR(box.v0, 10.0f / 256.0f, kEps);
    EXPECT_NEAR(box.v1, 18.0f / 256.0f, kEps);
}

TEST(BlitDestToPlane, BackBufferIsNotDrawnOnPlaneTile)
{
    auto layout = MakeLayout();
    const uint32_t span = 40u * 256u;
    auto blit = MakeBlit(0x10000 + span + 10 * 40 + 4, /*rows=*/8, /*words=*/2);
    // A back-buffer write doesn't belong on the front-buffer tile → invalid.
    EXPECT_FALSE(MapBlitDestToPlane(blit, layout).valid);
}

TEST(BlitDestToPlane, ReportsSecondPlaneIndex)
{
    auto layout = MakeLayout();
    layout.bplCount = 2;
    layout.bplBase[1] = 0x20000;
    auto blit = MakeBlit(0x20000 + 5 * 40 + 0, /*rows=*/4, /*words=*/1);
    auto box = MapBlitDestToPlane(blit, layout);
    ASSERT_TRUE(box.valid);
    EXPECT_EQ(box.plane, 1);
}

TEST(AmigaScreenMap, BuildDetectsHiresAndCrop)
{
    adm::AmigaEmulator::DisplayGeometry geom;
    geom.fullW = 720; // > 400 → hires
    geom.fullH = 287;
    geom.cropX = 0;
    geom.cropY = 0;
    geom.visibleLeftBorder = 0;
    geom.frameYAdjust = 0;

    auto m = AmigaScreenMap::Build(geom, 720, 287);
    ASSERT_TRUE(m.valid);
    EXPECT_FLOAT_EQ(m.loresScale, 2.0f);
    EXPECT_FLOAT_EQ(m.loresTexW, 360.0f); // 720 / 2
}
