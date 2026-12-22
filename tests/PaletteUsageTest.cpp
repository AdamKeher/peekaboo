#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "../src/core/FrameColourCount.h"
#include "../src/core/PaletteUsage.h"

using namespace adm::core;

namespace {

constexpr int kOcs = 0;
constexpr int kEcs = 1 | 2; // ECS Agnus + ECS Denise
constexpr int kAga = 1 | 2 | kChipsetMaskAga;

// DMAEN + BPLEN, and SPREN when asked.
Custom Screen(uint16_t bplcon0, bool sprites = false)
{
    Custom regs{};
    regs.dmaconr = static_cast<uint16_t>(0x0300 | (sprites ? 0x0020 : 0));
    regs.bplcon0 = bplcon0;
    return regs;
}

uint32_t Range(int first, int last)
{
    uint32_t mask = 0;
    for (int n = first; n <= last; ++n)
        mask |= 1u << n;
    return mask;
}

} // namespace

TEST(PaletteUsageTest, IndexedScreenReachesTwoToThePlanes)
{
    const auto u = DescribePaletteUsage(Screen(0x4200), kOcs); // 4 planes
    EXPECT_EQ(u.planes, 4);
    EXPECT_EQ(u.bitplanes, Range(0, 15));
    EXPECT_EQ(u.sprites, 0u);
    EXPECT_EQ(u.staticColours, 16);
}

TEST(PaletteUsageTest, BitplaneDmaOffLeavesOnlyTheBackground)
{
    Custom regs = Screen(0x5200);
    regs.dmaconr = 0x0200; // DMAEN without BPLEN
    auto u = DescribePaletteUsage(regs, kOcs);
    EXPECT_EQ(u.bitplanes, 1u);
    EXPECT_EQ(u.staticColours, 1);

    regs.dmaconr = 0x0100; // BPLEN without the master enable
    u = DescribePaletteUsage(regs, kOcs);
    EXPECT_FALSE(u.bitplaneDma);
    EXPECT_EQ(u.bitplanes, 1u);
}

TEST(PaletteUsageTest, SixPlanesAreExtraHalfBriteUnlessAgaKillsIt)
{
    auto u = DescribePaletteUsage(Screen(0x6200), kOcs);
    EXPECT_TRUE(u.extraHalfBrite);
    EXPECT_EQ(u.bitplanes, 0xFFFFFFFFu);
    EXPECT_EQ(u.staticColours, 64);

    Custom regs = Screen(0x6200);
    regs.bplcon2 = 0x0200; // KILLEHB
    u = DescribePaletteUsage(regs, kAga);
    EXPECT_FALSE(u.extraHalfBrite);
    EXPECT_EQ(u.staticColours, 64); // 64 pens instead: 0-63

    u = DescribePaletteUsage(regs, kOcs); // OCS has no KILLEHB
    EXPECT_TRUE(u.extraHalfBrite);
}

TEST(PaletteUsageTest, Ham6ReachesSixteenBasePens)
{
    const auto u = DescribePaletteUsage(Screen(0x6A00), kOcs);
    EXPECT_TRUE(u.ham);
    EXPECT_EQ(u.bitplanes, Range(0, 15));
    EXPECT_EQ(u.staticColours, 4096); // the whole OCS colour space
}

TEST(PaletteUsageTest, Ham8ReachesEveryOneOfTheFirst32)
{
    const auto u = DescribePaletteUsage(Screen(0x0A10), kAga); // BPU3 set: 8 planes
    EXPECT_EQ(u.planes, 8);
    EXPECT_TRUE(u.ham);
    EXPECT_EQ(u.bitplanes, 0xFFFFFFFFu);
    EXPECT_EQ(u.staticColours, (1 << 18) + 64);
}

TEST(PaletteUsageTest, OcsIgnoresTheFourthBpuBit)
{
    const auto u = DescribePaletteUsage(Screen(0x0210), kOcs);
    EXPECT_EQ(u.planes, 0);
    EXPECT_EQ(u.bitplanes, 1u);
}

TEST(PaletteUsageTest, DualPlayfieldSkipsPlayfieldTwosTransparentPen)
{
    // Six planes: three each. PF1 0-7, PF2 9-15 (its pen 0, COLOR08, is transparent).
    const auto u = DescribePaletteUsage(Screen(0x6600), kOcs);
    EXPECT_TRUE(u.dualPlayfield);
    EXPECT_FALSE(u.extraHalfBrite);
    EXPECT_EQ(u.bitplanes, Range(0, 7) | Range(9, 15));
    EXPECT_EQ(u.staticColours, 15);

    // Three planes: PF1 two (0-3), PF2 one (9).
    const auto three = DescribePaletteUsage(Screen(0x3600), kOcs);
    EXPECT_EQ(three.bitplanes, Range(0, 3) | (1u << 9));
}

TEST(PaletteUsageTest, AgaMovesPlayfieldTwoByPf2of)
{
    Custom regs = Screen(0x4600); // 2 + 2 planes
    regs.bplcon3 = 0x1000;        // PF2OF = 4: offset 16
    auto u = DescribePaletteUsage(regs, kAga);
    EXPECT_EQ(u.bitplanes, Range(0, 3) | Range(17, 19));

    // Never written on AGA reads as the reset value, PF2OF = 3: offset 8.
    regs.bplcon3 = 0;
    u = DescribePaletteUsage(regs, kAga);
    EXPECT_EQ(u.bitplanes, Range(0, 3) | Range(9, 11));

    // PF2OF means nothing to OCS.
    regs.bplcon3 = 0x1000;
    u = DescribePaletteUsage(regs, kOcs);
    EXPECT_EQ(u.bitplanes, Range(0, 3) | Range(9, 11));
}

TEST(PaletteUsageTest, AgaBplamXorsEveryBitplanePen)
{
    Custom regs = Screen(0x2200); // 2 planes: pens 0-3
    regs.bplcon4 = 0x1011;        // BPLAM $10
    // Pixels 0-3 select COLOR16-19; COLOR00 stays reachable as the border.
    const auto u = DescribePaletteUsage(regs, kAga);
    EXPECT_EQ(u.bitplanes, 1u | Range(16, 19));
    EXPECT_EQ(u.staticColours, 5);
}

TEST(PaletteUsageTest, SpritePairsHaveThreePensEach)
{
    const auto u = DescribePaletteUsage(Screen(0x1200, true), kOcs);
    EXPECT_EQ(u.sprites, Range(17, 19) | Range(21, 23) | Range(25, 27) | Range(29, 31));
    EXPECT_EQ(u.bitplanes, Range(0, 1));
    EXPECT_EQ(u.staticColours, 2 + 12);
}

TEST(PaletteUsageTest, AnAttachedPairReachesFifteenPens)
{
    Custom regs = Screen(0x1200, true);
    regs.spr[1].ctl = 0x0080; // sprite 1 attached to sprite 0
    const auto u = DescribePaletteUsage(regs, kOcs);
    EXPECT_EQ(u.sprites, Range(17, 31));
}

TEST(PaletteUsageTest, NoSpriteDmaNoSpritePens)
{
    const auto u = DescribePaletteUsage(Screen(0x1200, false), kOcs);
    EXPECT_EQ(u.sprites, 0u);
}

TEST(PaletteUsageTest, AgaSpriteBanksFollowEsprmAndOsprm)
{
    Custom regs = Screen(0x1200, true);
    regs.bplcon4 = 0x0001; // even sprites bank 0, odd sprites bank 1
    auto u = DescribePaletteUsage(regs, kAga);
    EXPECT_EQ(u.sprites, Range(1, 3) | Range(5, 7) | Range(9, 11) | Range(13, 15) | Range(17, 19) |
                             Range(21, 23) | Range(25, 27) | Range(29, 31));

    // Never written reads as the reset value $0011: both at 16, as on OCS.
    regs.bplcon4 = 0;
    u = DescribePaletteUsage(regs, kAga);
    EXPECT_EQ(u.sprites, Range(17, 19) | Range(21, 23) | Range(25, 27) | Range(29, 31));
}

TEST(PaletteUsageTest, EcsDescribesLikeOcs)
{
    Custom regs = Screen(0x4600); // 2 + 2 planes, dual playfield
    regs.bplcon3 = 0x1020;        // PF2OF 4 and BRDRBLNK: neither changes a pen on ECS
    EXPECT_EQ(DescribePaletteUsage(regs, kEcs).bitplanes,
              DescribePaletteUsage(regs, kOcs).bitplanes);
}

TEST(PaletteUsageTest, ABlackPenIsOnlyCountedWhenReachable)
{
    Custom regs = Screen(0x2200); // pens 0-3
    for (int n = 0; n < 32; ++n)
        regs.color[n] = 0x0FFF;
    EXPECT_FALSE(ReachablePenIsBlack(DescribePaletteUsage(regs, kOcs), regs));

    regs.color[8] = 0x0000; // out of reach of two planes
    EXPECT_FALSE(ReachablePenIsBlack(DescribePaletteUsage(regs, kOcs), regs));

    regs.color[3] = 0x0000;
    EXPECT_TRUE(ReachablePenIsBlack(DescribePaletteUsage(regs, kOcs), regs));
}

TEST(PaletteUsageTest, HalfBriteMakesBlackFromTheDarkestPens)
{
    Custom regs = Screen(0x6200); // EHB
    for (int n = 0; n < 32; ++n)
        regs.color[n] = 0x0FFF;
    regs.color[5] = 0x0111; // halves to $000
    EXPECT_TRUE(ReachablePenIsBlack(DescribePaletteUsage(regs, kOcs), regs));

    regs.color[5] = 0x0112; // blue halves to 1
    EXPECT_FALSE(ReachablePenIsBlack(DescribePaletteUsage(regs, kOcs), regs));
}

TEST(PaletteUsageTest, ASpritePenCanBeTheBlackOne)
{
    Custom regs = Screen(0x1200, true);
    for (int n = 0; n < 32; ++n)
        regs.color[n] = 0x0FFF;
    regs.color[18] = 0x0000;
    EXPECT_TRUE(ReachablePenIsBlack(DescribePaletteUsage(regs, kOcs), regs));
}

TEST(DistinctColourCounterTest, CountsDistinctXrgbIgnoringTheTopByte)
{
    // Two rows of four, with a padded pitch: the padding must not be counted.
    const uint32_t pad = 0x00ABCDEF;
    const std::vector<uint32_t> pixels = {
        0xFF000000, 0x00000000, 0x00FF0000, 0x00FF0000, pad,
        0x00FF0000, 0x0000FF00, 0x120000FF, 0x000000FF, pad,
    };
    DistinctColourCounter counter;
    EXPECT_EQ(counter.Count(pixels.data(), 4, 2, 5 * 4, 4), 4);
    EXPECT_TRUE(counter.SawBlack());
    // Again: what one count marked is cleared for the next.
    EXPECT_EQ(counter.Count(pixels.data(), 4, 2, 5 * 4, 4), 4);
    EXPECT_EQ(counter.Count(pixels.data() + 2, 1, 1, 5 * 4, 4), 1);
    EXPECT_FALSE(counter.SawBlack()); // that one pixel was red
}

TEST(DistinctColourCounterTest, CountsSixteenBitPixelsWhole)
{
    const std::vector<uint16_t> pixels = {0x0000, 0xF800, 0xF800, 0x07E0, 0x001F, 0x0000};
    DistinctColourCounter counter;
    EXPECT_EQ(counter.Count(pixels.data(), 6, 1, 12, 2), 4);
}

TEST(DistinctColourCounterTest, ARowStartsAfresh)
{
    // Row 2 begins with the colour row 1 ended on; it is one colour, counted once.
    const std::vector<uint32_t> pixels = {0x111111, 0x222222, 0x222222, 0x333333};
    DistinctColourCounter counter;
    EXPECT_EQ(counter.Count(pixels.data(), 2, 2, 8, 4), 3);
}

TEST(DistinctColourCounterTest, NothingToCount)
{
    DistinctColourCounter counter;
    const uint32_t pixel = 0;
    EXPECT_EQ(counter.Count(nullptr, 4, 4, 16, 4), 0);
    EXPECT_EQ(counter.Count(&pixel, 0, 1, 4, 4), 0);
    EXPECT_EQ(counter.Count(&pixel, 1, 1, 4, 3), 0);
    counter.Release();
    EXPECT_EQ(counter.Count(&pixel, 1, 1, 4, 4), 1);
}

TEST(DistinctColourCounterTest, APitchNarrowerThanARowCountsZero)
{
    // Four pixels a row, a pitch of two: the caller has the geometry wrong, and the buffer is
    // height * pitch bytes, so a row's whole width would read past its end. Nothing is counted,
    // as HashFramebuffer hashes nothing. (The backing store here is larger, so that the old
    // over-read stayed inside it.)
    const std::vector<uint32_t> pixels = {0x111111, 0x222222, 0x333333, 0x444444,
                                          0x555555, 0x666666, 0x777777, 0x888888};
    DistinctColourCounter counter;
    EXPECT_EQ(counter.Count(pixels.data(), 4, 2, 8, 4), 0);
    EXPECT_EQ(counter.Count(pixels.data(), 4, 2, 4, 2), 0); // 16-bit: two pixels a pitch
    EXPECT_FALSE(counter.SawBlack());
    // A pitch of exactly a row still counts.
    EXPECT_EQ(counter.Count(pixels.data(), 4, 2, 16, 4), 8);
}
