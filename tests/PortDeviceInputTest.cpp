#include "core/InputConfig.h"
#include "core/PortDeviceInput.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>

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

namespace {

// PuAE's code, as libretro-mapper.c has it (adjust_analog_deadzone and the left-stick loop of
// an analog port), kept verbatim apart from the names, to check the host's copy against.
int PuaeAdjust(int analog_axis, int analog_deadzone, int analog_mag)
{
    float max = 32768.0f;
    float range = max - analog_deadzone;
    float norm = (analog_mag - analog_deadzone) / range;
    float scale = norm / analog_mag * max;
    return analog_axis * scale;
}

adm::core::AnalogPots PuaeLoop(int lx, int ly, int opt_analogmouse_deadzone)
{
    adm::core::AnalogPots out;
    int analog_deadzone = opt_analogmouse_deadzone * 32768.0f / 100.0f;
    int analog_stick[2] = {lx, ly};
    float analog_mag =
        sqrt((analog_stick[0] * analog_stick[0]) + (analog_stick[1] * analog_stick[1]));
    if (analog_mag <= analog_deadzone)
        analog_stick[0] = analog_stick[1] = 0;
    if (abs(analog_stick[0]) > 0) {
        out.sendX = true;
        out.x = PuaeAdjust(analog_stick[0], analog_deadzone, analog_mag);
    }
    if (abs(analog_stick[1]) > 0) {
        out.sendY = true;
        out.y = PuaeAdjust(analog_stick[1], analog_deadzone, analog_mag);
    }
    return out;
}

int PuaeProcessAnalogmouse(int analog_axis, int analog_deadzone, int analog_mag, float mouse_speed,
                           float mouse_multiplier, float* sub_pixel_remainder)
{
    int mouse_axis = 0;
    if (analog_axis) {
        int analog_adjusted = PuaeAdjust(analog_axis, analog_deadzone, analog_mag);
        float delta = analog_adjusted * 10.0f * mouse_speed / (32768.0f / mouse_multiplier);
        mouse_axis = delta + *sub_pixel_remainder;
        if (fabs(delta) < 0.1f)
            *sub_pixel_remainder = 0;
        else
            *sub_pixel_remainder += delta - mouse_axis;
        if (fabs(*sub_pixel_remainder) > 1.0f)
            *sub_pixel_remainder = 0;
    } else
        *sub_pixel_remainder = 0;
    return mouse_axis;
}

// PuAE's per-frame stick-to-mouse step (the left or right stick block of its mapper).
adm::core::MouseStep PuaeMouseLoop(int lx, int ly, int opt_analogmouse_deadzone, float speed,
                                   float rest[2])
{
    int analog_deadzone = opt_analogmouse_deadzone * 32768.0f / 100.0f;
    int analog_stick[2] = {lx, ly};
    float analog_mag =
        sqrt((analog_stick[0] * analog_stick[0]) + (analog_stick[1] * analog_stick[1]));
    if (analog_mag <= analog_deadzone)
        analog_stick[0] = analog_stick[1] = 0;
    adm::core::MouseStep out;
    out.dx =
        PuaeProcessAnalogmouse(analog_stick[0], analog_deadzone, analog_mag, speed, 1, &rest[0]);
    out.dy =
        PuaeProcessAnalogmouse(analog_stick[1], analog_deadzone, analog_mag, speed, 1, &rest[1]);
    return out;
}

} // namespace

// Night run part E (Q6): the analog stick mouse, frame after frame (the sub-pixel remainder
// carries), at every speed and deadzone the options offer, against PuAE's own code.
TEST(PortDeviceInput, TheStickMouseIsPuaes)
{
    for (int dz = 0; dz <= adm::core::kMaxAnalogDeadzone; dz += 10) {
        for (int percent = 10; percent <= 300; percent += 30) {
            const float speed = static_cast<float>(std::atof(
                (std::to_string(percent / 100) + "." + std::to_string(percent / 10 % 10)).c_str()));
            for (int x = -32767; x <= 32767; x += 4099) {
                for (int y = -32767; y <= 32767; y += 5101) {
                    float want[2] = {0, 0}, got[2] = {0, 0};
                    for (int frame = 0; frame < 6; ++frame) {
                        // The stick eases off as it goes, through the deadzone to rest.
                        const int sx = x / (frame + 1), sy = y / (frame + 1);
                        const adm::core::MouseStep a = PuaeMouseLoop(sx, sy, dz, speed, want);
                        const adm::core::MouseStep b =
                            adm::core::PuaeAnalogMouse(sx, sy, dz, speed, got);
                        ASSERT_EQ(b.dx, a.dx) << sx << "," << sy << " dz " << dz << " " << speed;
                        ASSERT_EQ(b.dy, a.dy) << sx << "," << sy << " dz " << dz << " " << speed;
                        ASSERT_EQ(got[0], want[0]);
                        ASSERT_EQ(got[1], want[1]);
                    }
                }
            }
        }
    }
    // Full right at speed 1.0 is ten counts a frame, nine the first (the rest is carried); a
    // stick in the deadzone moves nothing.
    float rest[2] = {0, 0};
    EXPECT_EQ(adm::core::PuaeAnalogMouse(32767, 0, 20, 1.0f, rest).dx, 9);
    EXPECT_EQ(adm::core::PuaeAnalogMouse(3000, 3000, 20, 3.0f, rest).dx, 0);
}

// Night run part E (Q6): the host applies PuAE's analog deadzone for a native core, as PuAE's
// own code computes it, over the whole stick at every deadzone the option offers.
TEST(PortDeviceInput, TheAnalogDeadzoneIsPuaes)
{
    for (int dz = 0; dz <= adm::core::kMaxAnalogDeadzone; dz += adm::core::kAnalogDeadzoneStep) {
        for (int x = -32767; x <= 32767; x += 1489) {
            for (int y = -32767; y <= 32767; y += 1777) {
                const adm::core::AnalogPots want = PuaeLoop(x, y, dz);
                const adm::core::AnalogPots got = adm::core::PuaeAnalogDeadzone(x, y, dz);
                ASSERT_EQ(got.sendX, want.sendX) << x << "," << y << " dz " << dz;
                ASSERT_EQ(got.sendY, want.sendY) << x << "," << y << " dz " << dz;
                ASSERT_EQ(got.x, want.x) << x << "," << y << " dz " << dz;
                ASSERT_EQ(got.y, want.y) << x << "," << y << " dz " << dz;
            }
        }
    }
    // The edges: full deflection one way, the diagonal past 32768, centred and just inside.
    EXPECT_EQ(adm::core::PuaeAnalogDeadzone(32767, 0, 20).x, PuaeLoop(32767, 0, 20).x);
    const adm::core::AnalogPots diagonal = adm::core::PuaeAnalogDeadzone(32767, -32767, 20);
    EXPECT_GT(diagonal.x, 32768);
    EXPECT_LT(diagonal.y, -32768);
    EXPECT_FALSE(adm::core::PuaeAnalogDeadzone(0, 0, 0).sendX);
    const adm::core::AnalogPots inside = adm::core::PuaeAnalogDeadzone(6000, 2000, 20);
    EXPECT_FALSE(inside.sendX || inside.sendY);
    // Out of the deadzone with one axis at 0: only the other is sent (the pot keeps its count).
    const adm::core::AnalogPots oneAxis = adm::core::PuaeAnalogDeadzone(20000, 0, 20);
    EXPECT_TRUE(oneAxis.sendX);
    EXPECT_FALSE(oneAxis.sendY);
}
