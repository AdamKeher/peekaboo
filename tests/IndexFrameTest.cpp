#include "core/IndexFrame.h"

#include <gtest/gtest.h>

#include <vector>

using namespace adm::core;

TEST(IndexFrameTest, LinesLandAtTheirDiwPositionWhateverTheirResolution)
{
    const std::vector<uint8_t> hires{1, 2, 3, 4};
    const std::vector<uint8_t> lores{7, 9};
    std::vector<IndexLine> lines(2);
    lines[0] = {0, 0x81 * 4, 4, 2, hires.data()}; // a hires line starting at DIW x $81
    lines[1] = {1, 0x80 * 4, 2, 4, lores.data()}; // a lores line starting at DIW x $80

    EXPECT_EQ(FinestIndexResolution(lines), 2);
    const IndexCanvas c = BuildIndexCanvas(lines, 2, 3);
    ASSERT_EQ(c.width, 1024);
    ASSERT_EQ(c.height, 3);
    const auto at = [&](int x, int y) { return c.data[static_cast<size_t>(y) * c.width + x]; };

    // Hires: one canvas pixel each, from column 2 * $81.
    EXPECT_EQ(at(0x102 - 1, 0), kIndexNoPlayfield);
    EXPECT_EQ(at(0x102, 0), 1);
    EXPECT_EQ(at(0x105, 0), 4);
    EXPECT_EQ(at(0x106, 0), kIndexNoPlayfield);
    // Lores on a hires canvas: two columns each, from column 2 * $80.
    EXPECT_EQ(at(0x100, 1), 7);
    EXPECT_EQ(at(0x101, 1), 7);
    EXPECT_EQ(at(0x102, 1), 9);
    EXPECT_EQ(at(0x103, 1), 9);
    EXPECT_EQ(at(0x104, 1), kIndexNoPlayfield);
    // A row nothing was drawn on.
    EXPECT_EQ(at(0x102, 2), kIndexNoPlayfield);
}

TEST(IndexFrameTest, AFinerLineOnACoarserCanvasKeepsItsLastPixelPerColumn)
{
    const std::vector<uint8_t> hires{1, 2, 3, 4};
    const std::vector<IndexLine> lines{{0, 0x81 * 4, 4, 2, hires.data()}};
    const IndexCanvas c = BuildIndexCanvas(lines, 1, 1);
    ASSERT_EQ(c.width, 512);
    EXPECT_EQ(c.data[0x81], 2);
    EXPECT_EQ(c.data[0x82], 4);
}

TEST(IndexFrameTest, BorderLinesAndRowsOutsideTheCanvasAreSkipped)
{
    const std::vector<uint8_t> px{5};
    const std::vector<IndexLine> lines{{0, 0, 0, 4, px.data()}, {9, 0, 1, 4, px.data()}};
    const IndexCanvas c = BuildIndexCanvas(lines, 1, 2);
    for (uint8_t v : c.data)
        EXPECT_EQ(v, kIndexNoPlayfield);
}
