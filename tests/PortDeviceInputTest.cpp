#include "core/PortDeviceInput.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cmath>

using namespace adm::core;

namespace {

nlohmann::json J(const char* text) { return nlohmann::json::parse(text); }

} // namespace

// The core places the pen at (v + 0x7fff) * size / 0xffff; every pixel of every picture size
// Peekaboo meets has to come back as itself, not its neighbour.
TEST(PortDeviceInput, EveryPixelRoundTripsThroughTheCoresFormula)
{
    for (int size : {1, 2, 3, 200, 256, 283, 288, 320, 360, 362, 568, 576, 640, 720, 724, 1440}) {
        for (int p = 0; p < size; ++p) {
            for (double within : {0.0, 0.25, 0.999}) {
                const int16_t v = LightgunAxisFromPixel(p + within, size);
                ASSERT_EQ(LightgunAxisToPixel(v, size), p) << "size " << size << " pixel " << p;
                ASSERT_GE(v, -kLightgunMax);
                ASSERT_LE(v, kLightgunMax);
            }
        }
    }
}

TEST(PortDeviceInput, OffThePictureClampsToTheEdge)
{
    EXPECT_EQ(LightgunAxisToPixel(LightgunAxisFromPixel(-40, 720), 720), 0);
    EXPECT_EQ(LightgunAxisToPixel(LightgunAxisFromPixel(9000, 720), 720), 719);
    EXPECT_EQ(LightgunAxisFromPixel(10, 0), 0);
    // The libretro extremes land on the first and last pixel.
    EXPECT_EQ(LightgunAxisToPixel(-kLightgunMax, 720), 0);
    EXPECT_EQ(LightgunAxisToPixel(kLightgunMax, 720), 719);
}

TEST(PortDeviceInput, PixelsBecomeFractionsAtTheirCentres)
{
    PenPoint p = PenFromPixel(100, 50, 720, 576);
    EXPECT_TRUE(p.inside);
    EXPECT_DOUBLE_EQ(p.u, 100.5 / 720);
    EXPECT_DOUBLE_EQ(p.v, 50.5 / 576);
    EXPECT_EQ(PenPixel(p.u, 720), 100);
    EXPECT_EQ(PenPixel(p.v, 576), 50);
    // Same spot on a picture half the size: the pixel under it.
    EXPECT_EQ(PenPixel(p.u, 360), 50);

    p = PenFromPixel(-3, 700, 720, 576);
    EXPECT_FALSE(p.inside);
    EXPECT_EQ(PenPixel(p.u, 720), 0);
    EXPECT_EQ(PenPixel(p.v, 576), 575);
    EXPECT_FALSE(PenFromPixel(0, 0, 0, 576).inside);
    EXPECT_FALSE(PenFromPixel(NAN, 0, 720, 576).inside);
}

TEST(PortDeviceInput, TheViewMapsOntoThePicture)
{
    // A 720 x 576 picture drawn at (100, 40), twice its size.
    const float x0 = 100, y0 = 40, x1 = 100 + 1440, y1 = 40 + 1152;
    PenPoint p = PenFromView(x0, y0, x0, y0, x1, y1);
    EXPECT_TRUE(p.inside);
    EXPECT_EQ(PenPixel(p.u, 720), 0);
    EXPECT_EQ(PenPixel(p.v, 576), 0);
    p = PenFromView(x0 + 2 * 300 + 1, y0 + 2 * 200 + 1.5f, x0, y0, x1, y1);
    EXPECT_EQ(PenPixel(p.u, 720), 300);
    EXPECT_EQ(PenPixel(p.v, 576), 200);
    // The far edge is outside, clamped onto the last pixel.
    p = PenFromView(x1, y1, x0, y0, x1, y1);
    EXPECT_FALSE(p.inside);
    EXPECT_EQ(PenPixel(p.u, 720), 719);
    EXPECT_EQ(PenPixel(p.v, 576), 575);
    p = PenFromView(x0 - 50, y0 + 10, x0, y0, x1, y1);
    EXPECT_FALSE(p.inside);
    EXPECT_EQ(PenPixel(p.u, 720), 0);
    EXPECT_FALSE(PenFromView(0, 0, 10, 10, 10, 20).inside);
}

TEST(PortDeviceInput, TheLeadIsAskedForShort)
{
    const PenPoint p = PenFromPixel(300, 100, 720, 576);
    EXPECT_EQ(LightgunAxisToPixel(LightgunAxisForPen(p.u, 720, 0), 720), 300);
    EXPECT_EQ(LightgunAxisToPixel(LightgunAxisForPen(p.u, 720, 1), 720), 299);
    EXPECT_EQ(LightgunAxisToPixel(LightgunAxisForPen(p.u, 720, 3), 720), 297);
    // Nothing left of the first pixel to ask for.
    EXPECT_EQ(LightgunAxisToPixel(LightgunAxisForPen(0.0, 720, 1), 720), 0);
}

TEST(PortDeviceInput, StickDeflectionIsLibretrosRange)
{
    EXPECT_EQ(AnalogAxisFromUnit(0.0), 0);
    EXPECT_EQ(AnalogAxisFromUnit(1.0), 32767);
    EXPECT_EQ(AnalogAxisFromUnit(-1.0), -32767);
    EXPECT_EQ(AnalogAxisFromUnit(0.5), 16384);
    EXPECT_EQ(AnalogAxisFromUnit(7.0), 32767);
    EXPECT_EQ(AnalogAxisFromUnit(NAN), 0);
}

TEST(PortDeviceInput, LightpenArguments)
{
    LightpenArgs a;
    EXPECT_EQ(ParseLightpenArgs(J(R"({"x": 120, "y": 80.5})"), a), "");
    EXPECT_EQ(a.amigaPort, 1);
    EXPECT_DOUBLE_EQ(*a.x, 120);
    EXPECT_DOUBLE_EQ(*a.y, 80.5);
    EXPECT_FALSE(a.trigger.has_value());
    EXPECT_FALSE(a.release);

    EXPECT_EQ(ParseLightpenArgs(J(R"({"port": 1, "trigger": true})"), a), "");
    EXPECT_FALSE(a.x.has_value());
    EXPECT_TRUE(*a.trigger);
    EXPECT_EQ(ParseLightpenArgs(J(R"({"release": true})"), a), "");
    EXPECT_TRUE(a.release);

    EXPECT_NE(ParseLightpenArgs(J(R"({})"), a), "");
    EXPECT_NE(ParseLightpenArgs(J(R"({"x": 4})"), a).find("together"), std::string::npos);
    EXPECT_NE(ParseLightpenArgs(J(R"({"x": "4", "y": 2})"), a), "");
    EXPECT_NE(ParseLightpenArgs(J(R"({"port": 0, "trigger": true})"), a).find("port 1"),
              std::string::npos);
    EXPECT_NE(ParseLightpenArgs(J(R"({"port": 2, "trigger": true})"), a), "");
    EXPECT_NE(ParseLightpenArgs(J(R"({"trigger": 1})"), a), "");
    EXPECT_NE(ParseLightpenArgs(J(R"({"release": true, "trigger": false})"), a), "");
}

TEST(PortDeviceInput, AnalogArguments)
{
    AnalogArgs a;
    EXPECT_EQ(ParseAnalogArgs(J(R"({"x": -1, "rightY": 0.25})"), a), "");
    EXPECT_EQ(a.amigaPort, 1);
    EXPECT_DOUBLE_EQ(*a.axes[0], -1.0);
    EXPECT_FALSE(a.axes[1].has_value());
    EXPECT_FALSE(a.axes[2].has_value());
    EXPECT_DOUBLE_EQ(*a.axes[3], 0.25);

    EXPECT_EQ(ParseAnalogArgs(J(R"({"port": 0, "y": 1})"), a), "");
    EXPECT_EQ(a.amigaPort, 0);
    EXPECT_EQ(ParseAnalogArgs(J(R"({"port": 0, "release": true})"), a), "");
    EXPECT_TRUE(a.release);

    EXPECT_NE(ParseAnalogArgs(J(R"({})"), a), "");
    EXPECT_NE(ParseAnalogArgs(J(R"({"x": 1.5})"), a).find("-1 to 1"), std::string::npos);
    EXPECT_NE(ParseAnalogArgs(J(R"({"x": "left"})"), a), "");
    EXPECT_NE(ParseAnalogArgs(J(R"({"release": true, "x": 0})"), a), "");
    EXPECT_STREQ(AnalogAxisArgName(2), "rightX");
    EXPECT_STREQ(AnalogAxisArgName(4), "");
}
