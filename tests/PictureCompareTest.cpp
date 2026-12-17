// The picture compare behind peekaboo-headless --expect: an offset search, line doubling, a
// channel tolerance and a share of pixels allowed to differ.

#include "core/PictureCompare.h"

#include <gtest/gtest.h>

#include <algorithm>

using namespace adm::core::picture;

namespace {

// A picture with enough structure that only one offset fits: a gradient with a block in it.
Image Pattern(int w, int h)
{
    Image img;
    img.width = w;
    img.height = h;
    img.rgb.resize(static_cast<size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t* p = &img.rgb[(static_cast<size_t>(y) * w + x) * 3];
            p[0] = static_cast<uint8_t>((x * 7) & 0xFF);
            p[1] = static_cast<uint8_t>((y * 11) & 0xFF);
            p[2] = static_cast<uint8_t>(((x / 5) ^ (y / 3)) * 40);
        }
    return img;
}

// The `w` x `h` window of `src` starting at (x0, y0).
Image Crop(const Image& src, int x0, int y0, int w, int h)
{
    Image out;
    out.width = w;
    out.height = h;
    out.rgb.resize(static_cast<size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            std::copy_n(src.At(x0 + x, y0 + y), 3, &out.rgb[(static_cast<size_t>(y) * w + x) * 3]);
    return out;
}

} // namespace

TEST(PictureCompare, IdenticalMatches)
{
    const Image a = Pattern(64, 40);
    const auto r = Compare(a, a, {});
    EXPECT_TRUE(r.match);
    EXPECT_EQ(r.differing, 0u);
    EXPECT_EQ(r.dx, 0);
    EXPECT_EQ(r.dy, 0);
}

TEST(PictureCompare, SearchFindsTheOffset)
{
    const Image capture = Pattern(80, 50);
    const Image reference = Crop(capture, 5, 3, 60, 40);
    CompareOptions o;
    EXPECT_FALSE(Compare(capture, reference, o).match);
    o.searchX = 8;
    o.searchY = 4;
    const auto r = Compare(capture, reference, o);
    EXPECT_TRUE(r.match);
    EXPECT_EQ(r.dx, 5);
    EXPECT_EQ(r.dy, 3);
    EXPECT_EQ(r.uncovered, 0u);
}

TEST(PictureCompare, OffsetCentresTheSearch)
{
    const Image capture = Pattern(80, 50);
    const Image reference = Crop(capture, 20, 10, 50, 30);
    CompareOptions o;
    o.offsetX = 19;
    o.offsetY = 11;
    o.searchX = 2;
    o.searchY = 2;
    const auto r = Compare(capture, reference, o);
    EXPECT_TRUE(r.match);
    EXPECT_EQ(r.dx, 20);
    EXPECT_EQ(r.dy, 10);
}

TEST(PictureCompare, RegionLimitsTheCompare)
{
    const Image reference = Pattern(40, 20);
    Image capture = reference;
    for (int y = 0; y < 20; ++y)
        capture.rgb[(static_cast<size_t>(y) * 40 + 2) * 3] ^= 0xFF; // column 2 is wrong
    CompareOptions o;
    EXPECT_FALSE(Compare(capture, reference, o).match);
    o.regionX = 10;
    o.regionW = 30;
    o.regionH = 20;
    const auto r = Compare(capture, reference, o);
    EXPECT_TRUE(r.match);
    EXPECT_EQ(r.pixels, 30u * 20u);
}

TEST(PictureCompare, ReferencePastTheEdgeIsUncovered)
{
    // The reference shows four columns more on the left than the capture has.
    const Image wide = Pattern(80, 30);
    const Image capture = Crop(wide, 4, 0, 76, 30);
    CompareOptions o;
    o.searchX = 6;
    auto r = Compare(capture, wide, o);
    EXPECT_EQ(r.dx, -4);
    EXPECT_EQ(r.differing, 0u);
    EXPECT_EQ(r.uncovered, 4u * 30u);
    EXPECT_TRUE(r.match);
    o.minCoverage = 0.99; // 95% covered is not enough for this caller
    r = Compare(capture, wide, o);
    EXPECT_FALSE(r.match);
}

TEST(PictureCompare, DoubledLinesScaleItself)
{
    const Image reference = Pattern(40, 20);
    Image capture;
    capture.width = 40;
    capture.height = 40;
    capture.rgb.resize(40 * 40 * 3);
    for (int y = 0; y < 40; ++y)
        std::copy_n(reference.At(0, y / 2), 40 * 3, &capture.rgb[static_cast<size_t>(y) * 40 * 3]);
    const auto r = Compare(capture, reference, {});
    EXPECT_EQ(r.scaleY, 2);
    EXPECT_TRUE(r.match);
}

TEST(PictureCompare, ToleranceAndShare)
{
    const Image reference = Pattern(20, 10);
    Image capture = reference;
    for (auto& b : capture.rgb)
        b = static_cast<uint8_t>(b > 250 ? b : b + 3);            // a palette a little off
    capture.rgb[0] = static_cast<uint8_t>(capture.rgb[0] ^ 0x80); // and one pixel wrong
    CompareOptions o;
    EXPECT_FALSE(Compare(capture, reference, o).match);
    o.channelTolerance = 4;
    auto r = Compare(capture, reference, o);
    EXPECT_EQ(r.differing, 1u);
    EXPECT_FALSE(r.match);
    o.maxDiffFraction = 0.01;
    r = Compare(capture, reference, o);
    EXPECT_TRUE(r.match);
    const Image diff = DiffImage(capture, reference, r, o);
    EXPECT_EQ(diff.At(0, 0)[0], 255);
    EXPECT_EQ(diff.At(1, 0)[0], reference.At(1, 0)[0] / 4);
}
