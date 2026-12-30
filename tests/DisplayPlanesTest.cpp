#include "core/DisplayPlanes.h"
#include "core/IndexFrame.h"

#include <gtest/gtest.h>

#include <vector>

using adm::AmigaEmulator;
using namespace adm::core;

namespace {

constexpr uint8_t kDrawn = 8;
constexpr uint8_t kPlayfield = 1;
constexpr uint8_t kHam = 2;
constexpr uint8_t kDualPlayfield = 4;

// An index frame of a few short lines, every one drawn and none showing a playfield until told.
struct IndexFrameBuilder
{
    static constexpr int kBytes = 32;
    std::vector<AmigaEmulator::IndexLineHeader> headers;
    std::vector<uint8_t> pixels;
    std::vector<AmigaEmulator::RegWriteEvent> writes;
    std::array<uint16_t, 256> start{};

    explicit IndexFrameBuilder(int lines)
        : headers(static_cast<size_t>(lines)),
          pixels(static_cast<size_t>(lines) * kBytes, kIndexNoPlayfield)
    {
        for (auto& h : headers)
            h.flags = kDrawn;
    }

    // A line of `values`, its first pixel at DIW x `x0Lores`.
    void Line(int row, int x0Lores, int pxShres, int planes, uint8_t flags,
              const std::vector<uint8_t>& values)
    {
        auto& h = headers[static_cast<size_t>(row)];
        h.x0Shres = static_cast<int16_t>(x0Lores * 4);
        h.count = static_cast<uint16_t>(values.size());
        h.pxShres = static_cast<uint8_t>(pxShres);
        h.flags = static_cast<uint8_t>(kDrawn | kPlayfield | flags);
        h.planes = static_cast<uint16_t>(planes);
        for (size_t i = 0; i < values.size(); ++i)
            pixels[static_cast<size_t>(row) * kBytes + i] = values[i];
    }

    void Colour(int index, uint16_t rgb) { start[static_cast<size_t>((0x180 >> 1) + index)] = rgb; }

    void Write(uint16_t vpos, uint16_t hpos, uint16_t reg, uint16_t value)
    {
        AmigaEmulator::RegWriteEvent ev{};
        ev.vpos = vpos;
        ev.hpos = hpos;
        ev.reg = reg;
        ev.value = value;
        ev.fromCopper = true;
        writes.push_back(ev);
    }

    DisplayPlanesInput Input(float left, float width, int top, int lines) const
    {
        DisplayPlanesInput in;
        in.headers = headers.data();
        in.pixels = pixels.data();
        in.lineCount = static_cast<int>(headers.size());
        in.lineBytes = kBytes;
        in.crop = {left, width, top, lines, true};
        in.start = start;
        in.writes = writes.data();
        in.writeCount = static_cast<int>(writes.size());
        return in;
    }
};

uint16_t ColourAt(const DisplayPlanesFrame& f, int plane, int x, int y)
{
    uint16_t c = 0xFFFF;
    EXPECT_TRUE(DisplayPlanesColourAt(f, plane, x, y, c));
    return c;
}

} // namespace

TEST(DisplayPlanes, TheCropIsTheEmulatorWindowsPictureAndTheLinesLandByDiwX)
{
    IndexFrameBuilder b(6);
    b.Line(2, 0x81, 4, 3, 0, {1, 2, 3, 4});
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 8, 1, 3));
    ASSERT_EQ(f.width, 8);
    ASSERT_EQ(f.height, 3);
    EXPECT_EQ(f.pixelsPerLores, 1);
    EXPECT_EQ(f.planeCount, 6);
    EXPECT_EQ(f.At(0, 1), kIndexNoPlayfield);
    EXPECT_EQ(f.At(1, 1), 1);
    EXPECT_EQ(f.At(4, 1), 4);
    EXPECT_EQ(f.At(5, 1), kIndexNoPlayfield);
    EXPECT_EQ(f.At(1, 0), kIndexNoPlayfield); // line 1: border
    EXPECT_EQ(f.LineAt(1), 2);
    EXPECT_FLOAT_EQ(f.LoresAt(1), 0x81);
}

TEST(DisplayPlanes, WithoutACropThePictureIsThePlayfieldsBoundingBox)
{
    IndexFrameBuilder b(6);
    b.Line(2, 0x81, 4, 2, 0, {1, 2, 3, 0});
    b.Line(3, 0x82, 4, 2, 0, {3, 3, 3, 3});
    DisplayPlanesInput in = b.Input(0, 0, 0, 0);
    in.crop.valid = false;
    const DisplayPlanesFrame f = BuildDisplayPlanes(in);
    EXPECT_EQ(f.width, 5);
    EXPECT_EQ(f.height, 2);
    EXPECT_EQ(f.topLine, 2);
    EXPECT_FLOAT_EQ(f.leftLores, 0x81);
    EXPECT_EQ(f.At(0, 1), kIndexNoPlayfield);
    EXPECT_EQ(f.At(4, 1), 3);
}

TEST(DisplayPlanes, AHiresLineMakesTheWholePictureHiresAndLoresLinesFillTwoColumns)
{
    IndexFrameBuilder b(4);
    b.Line(0, 0x80, 2, 1, 0, {1, 0, 1, 1});
    b.Line(1, 0x80, 4, 1, 0, {1, 0});
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 2, 0, 2));
    ASSERT_EQ(f.pixelsPerLores, 2);
    ASSERT_EQ(f.width, 4);
    EXPECT_EQ(f.At(0, 0), 1);
    EXPECT_EQ(f.At(1, 0), 0);
    EXPECT_EQ(f.At(0, 1), 1);
    EXPECT_EQ(f.At(1, 1), 1);
    EXPECT_EQ(f.At(2, 1), 0);
    EXPECT_EQ(f.At(3, 1), 0);
}

TEST(DisplayPlanes, APlaneAloneShowsItsOwnColourOverColour0)
{
    IndexFrameBuilder b(2);
    b.Line(0, 0x80, 4, 3, 0, {3, 0, 4});
    b.Colour(0, 0x111);
    b.Colour(1, 0xF00);
    b.Colour(2, 0x0F0);
    b.Colour(3, 0xFF0);
    b.Colour(4, 0x00F);
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 4, 0, 1));
    EXPECT_EQ(ColourAt(f, 0, 0, 0), 0xF00);
    EXPECT_EQ(ColourAt(f, 1, 0, 0), 0x0F0);
    EXPECT_EQ(ColourAt(f, 2, 0, 0), 0x111);
    EXPECT_EQ(ColourAt(f, 2, 2, 0), 0x00F);
    EXPECT_EQ(ColourAt(f, -1, 0, 0), 0xFF0);
    EXPECT_EQ(ColourAt(f, -1, 1, 0), 0x111);
    EXPECT_EQ(ColourAt(f, -1, 3, 0), 0x111); // the border is COLOR00

    std::vector<uint8_t> rgba;
    RenderDisplayPlanes(f, 0, true, rgba);
    ASSERT_EQ(rgba.size(), 4u * 4u);
    EXPECT_EQ(rgba[0], 0xFF);
    EXPECT_EQ(rgba[1], 0x00);
    EXPECT_EQ(rgba[4], 0x11);
}

TEST(DisplayPlanes, WithoutThePaletteAPlaneIsWhiteOnBlackAndTheBorderGrey)
{
    IndexFrameBuilder b(2);
    b.Line(0, 0x80, 4, 2, 0, {1, 2, 3});
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 4, 0, 1));
    std::vector<uint8_t> rgba;
    RenderDisplayPlanes(f, 1, false, rgba);
    EXPECT_EQ(rgba[0 * 4], 0);
    EXPECT_EQ(rgba[1 * 4], 255);
    EXPECT_EQ(rgba[2 * 4], 255);
    EXPECT_EQ(rgba[3 * 4], 36);
    RenderDisplayPlanes(f, -1, false, rgba);
    EXPECT_EQ(rgba[0 * 4], 85); // pen 1 of 4
    EXPECT_EQ(rgba[2 * 4], 255);
}

TEST(DisplayPlanes, AColourWrittenPartWayAlongALineChangesItFromWhereDeniseIs)
{
    IndexFrameBuilder b(3);
    b.Line(1, 0x80, 4, 1, 0, {0, 0, 0, 0, 0, 0, 0, 0});
    b.Colour(0, 0x000);
    b.Write(0, 100, 0x180, 0x00F); // an earlier line: line 1 starts with it
    b.Write(1, 70, 0x180, 0xF00);  // lores 2 * (70 - 4) = $84: column 4
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 8, 0, 3));
    EXPECT_EQ(ColourAt(f, -1, 3, 1), 0x00F);
    EXPECT_EQ(ColourAt(f, -1, 4, 1), 0xF00);
    EXPECT_EQ(ColourAt(f, -1, 7, 1), 0xF00);
    EXPECT_EQ(ColourAt(f, -1, 0, 2), 0xF00); // carried to the next line
    EXPECT_EQ(ColourAt(f, -1, 7, 0), 0x000); // line 0 starts before either
}

TEST(DisplayPlanes, APlaneIsDrawnOnOneBackgroundWhileTheCompositeKeepsTheCoppersBars)
{
    IndexFrameBuilder b(4);
    for (int row = 0; row < 4; ++row)
        b.Line(row, 0x80, 4, 1, 0, {0, 1, 0, 0, 0, 0});
    b.Colour(0, 0x000);
    b.Colour(1, 0xFFF);
    b.Write(1, 0, 0x180, 0xF00); // a bar on line 1, written before its left edge
    b.Write(1, 0, 0x182, 0x0F0); // and the plane's colour with it
    b.Write(2, 0, 0x180, 0x000);
    b.Write(2, 0, 0x182, 0xFFF);
    b.Write(3, 70, 0x180, 0x00F); // part way along line 3: column 4
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 8, 0, 4));
    EXPECT_EQ(f.background, 0x000); // three rows of four begin with it

    EXPECT_EQ(ColourAt(f, -1, 0, 1), 0xF00); // the composite has the bar
    EXPECT_EQ(ColourAt(f, -1, 6, 1), 0xF00); // in the border too
    EXPECT_EQ(ColourAt(f, 0, 0, 1), 0x000);  // the plane's 0 bits don't
    EXPECT_EQ(ColourAt(f, 0, 6, 1), 0x000);  // nor its border
    EXPECT_EQ(ColourAt(f, 0, 1, 1), 0x0F0);  // its 1 bits keep the copper's colour
    EXPECT_EQ(ColourAt(f, -1, 5, 3), 0x00F);
    EXPECT_EQ(ColourAt(f, 0, 5, 3), 0x000);

    std::vector<uint8_t> rgba;
    RenderDisplayPlanes(f, 0, true, rgba);
    const size_t row1 = 1u * 8u * 4u;
    EXPECT_EQ(rgba[row1 + 0], 0x00);     // pixel 0: the background, not the bar's red
    EXPECT_EQ(rgba[row1 + 4 + 1], 0xFF); // pixel 1: green
}

TEST(DisplayPlanes, TheBackgroundIsTheColour0MostRowsBeginWith)
{
    IndexFrameBuilder b(3);
    b.Colour(0, 0x123); // the frame starts with a colour left over from the last
    b.Write(0, 0, 0x180, 0x000);
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 4, 0, 3));
    EXPECT_EQ(f.background, 0x000);
}

TEST(DisplayPlanes, SixPlanesAreExtraHalfBrite)
{
    IndexFrameBuilder b(1);
    b.Line(0, 0x80, 4, 6, 0, {32, 33});
    b.Colour(0, 0xEEE);
    b.Colour(1, 0x864);
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 2, 0, 1));
    EXPECT_EQ(ColourAt(f, -1, 0, 0), 0x777);
    EXPECT_EQ(ColourAt(f, -1, 1, 0), 0x432);
    EXPECT_EQ(ColourAt(f, 5, 1, 0), 0x777); // plane 6 alone: pen 32
}

// A six-plane AGA line whose later fetches carried planes 7 and 8 (the copper raised BPU part
// way along it): pens of 64 and up are past Extra Half-Brite's 32 colours and go on the grey
// ramp, as any pen past COLOR31 does. They read past the 32 colour registers before.
TEST(DisplayPlanes, EhbPenAbove63StaysInPalette)
{
    IndexFrameBuilder b(1);
    b.Line(0, 0x80, 4, 6, 0, {0xC1, 0x40, 0x3F});
    b.Colour(31, 0x864);
    DisplayPlanesInput in = b.Input(0x80, 3, 0, 1);
    in.aga = true;
    const DisplayPlanesFrame f = BuildDisplayPlanes(in);
    EXPECT_EQ(ColourAt(f, -1, 0, 0), 0xFFF); // pen 193: the top of a 64-step ramp
    EXPECT_EQ(ColourAt(f, -1, 1, 0), 0xFFF); // pen 64
    EXPECT_EQ(ColourAt(f, -1, 2, 0), 0x432); // pen 63: still COLOR31 at half brightness
    EXPECT_EQ(ColourAt(f, 7, 0, 0), 0xFFF);  // plane 8 alone: pen 128
}

TEST(DisplayPlanes, DualPlayfieldSplitsThePlanesAndBplcon2SaysWhichIsInFront)
{
    IndexFrameBuilder b(2);
    b.Line(0, 0x80, 4, 4, kDualPlayfield, {0b0010, 0b0011});
    b.Line(1, 0x80, 4, 4, kDualPlayfield, {0b0010, 0b0011});
    b.Colour(1, 0x100);
    b.Colour(9, 0x009);
    b.Write(0, 200, 0x104, 0x0040); // PF2PRI from line 1
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 2, 0, 2));
    EXPECT_EQ(ColourAt(f, -1, 0, 0), 0x009); // plane 2: playfield 2's pen 1
    EXPECT_EQ(ColourAt(f, -1, 1, 0), 0x100); // both: playfield 1 in front
    EXPECT_EQ(ColourAt(f, -1, 1, 1), 0x009); // PF2PRI: playfield 2 in front
    EXPECT_EQ(ColourAt(f, 1, 1, 0), 0x009);  // plane 2 alone
}

TEST(DisplayPlanes, HamHoldsTheColourAlongTheLine)
{
    IndexFrameBuilder b(1);
    b.Line(0, 0x80, 4, 6, kHam, {0x01, 0x2F, 0x15, 0x3A});
    b.Colour(1, 0x123);
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 4, 0, 1));
    EXPECT_EQ(ColourAt(f, -1, 0, 0), 0x123);
    EXPECT_EQ(ColourAt(f, -1, 1, 0), 0xF23); // modify red
    EXPECT_EQ(ColourAt(f, -1, 2, 0), 0xF25); // modify blue
    EXPECT_EQ(ColourAt(f, -1, 3, 0), 0xFA5); // modify green
}

TEST(DisplayPlanes, APlanesPointerIsAsItsFirstLineBeganAndReloadsAreListed)
{
    IndexFrameBuilder b(6);
    b.Line(2, 0x80, 4, 2, 0, {1});
    b.Line(3, 0x80, 4, 2, 0, {1});
    b.Line(4, 0x80, 4, 2, 0, {1});
    b.start[0x0E0 >> 1] = 0x0001; // BPL1PT $10000 as the frame began
    b.start[0x092 >> 1] = 0x0038; // DDFSTRT
    b.Write(1, 10, 0x0E0, 0x0002);
    b.Write(1, 12, 0x0E2, 0x0000);
    b.Write(2, 0x10, 0x0E6, 0x4000); // BPL2PTL before line 2's fetch
    b.Write(3, 0x10, 0x0E2, 0x1000); // reloaded on line 3
    b.Write(5, 0x10, 0x0E2, 0x8000); // after the display: not a reload
    const DisplayPlanesFrame f = BuildDisplayPlanes(b.Input(0x80, 1, 0, 6));
    const auto& bpl1 = f.planes[0];
    EXPECT_TRUE(bpl1.active);
    EXPECT_EQ(bpl1.firstLine, 2);
    EXPECT_EQ(bpl1.lastLine, 4);
    EXPECT_EQ(bpl1.pointer, 0x20000u);
    ASSERT_EQ(bpl1.reloads.size(), 1u);
    EXPECT_EQ(bpl1.reloads[0].line, 3);
    EXPECT_EQ(bpl1.reloads[0].pointer, 0x21000u);
    EXPECT_EQ(f.planes[1].pointer, 0x4000u);
    EXPECT_FALSE(f.planes[2].active);
    EXPECT_EQ(f.maxPlanes, 2);
}

TEST(DisplayPlanes, AnAgaMachineHasEightPlanes)
{
    IndexFrameBuilder b(1);
    b.Line(0, 0x80, 4, 8, 0, {0x80});
    DisplayPlanesInput in = b.Input(0x80, 1, 0, 1);
    in.aga = true;
    const DisplayPlanesFrame f = BuildDisplayPlanes(in);
    EXPECT_EQ(f.planeCount, 8);
    EXPECT_TRUE(f.planes[7].active);
    EXPECT_EQ(f.maxPlanes, 8);
}
