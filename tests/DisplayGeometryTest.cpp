#include "core/AmigaEmulator.h"
#include "core/AmigaScreenMap.h"
#include "core/EmulatorOptions.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <vector>

// Display geometry (Preferences > Video > Display Geometry): the core's crop and position options.
// Two things have to hold for them to be usable in a debugger. The picture has to keep its
// shape - a cropped frame drawn at the whole frame's aspect is stretched - and every overlay has
// to land where it did on the uncropped picture, because they all map an Amiga coordinate onto
// the picture through the geometry the core reports (AmigaScreenMap).
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "puae_libretro.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "puae_libretro.dylib";
#else
constexpr const char* kCoreName = "puae_libretro.so";
#endif

using adm::core::EmulatorOptionInfo;
using adm::core::FindEmulatorOption;

std::vector<std::string> Values(const EmulatorOptionInfo& option)
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < option.valueCount; ++i)
        out.emplace_back(option.values[i].value);
    return out;
}

// What the core builds at runtime with CORE_OPTION_VALUE_RANGE: auto, 0, 1..up, -down..-1.
std::vector<std::string> CoreRange(int up, int down)
{
    std::vector<std::string> out{"auto", "0"};
    for (int v = 1; v <= up; ++v)
        out.push_back(std::to_string(v));
    for (int v = -down; v <= -1; ++v)
        out.push_back(std::to_string(v));
    return out;
}

TEST(DisplayGeometry, PositionOptionsOfferTheCoresWholeRangeInItsOrder)
{
    const auto* vertical = FindEmulatorOption("puae_vertical_pos");
    const auto* horizontal = FindEmulatorOption("puae_horizontal_pos");
    ASSERT_NE(vertical, nullptr);
    ASSERT_NE(horizontal, nullptr);
    EXPECT_EQ(Values(*vertical), CoreRange(70, 20));
    EXPECT_EQ(Values(*horizontal), CoreRange(40, 40));

    // Every label is distinct and says which way it moves.
    std::set<std::string> labels;
    for (std::size_t i = 0; i < horizontal->valueCount; ++i)
        EXPECT_TRUE(labels.insert(horizontal->values[i].label).second);
    EXPECT_STREQ(horizontal->values[2].label, "+1");
    EXPECT_STREQ(horizontal->values[horizontal->valueCount - 1].label, "-1");
}

TEST(DisplayGeometry, DefaultsAreTheCoresSoNothingMovesUntilAsked)
{
    EXPECT_EQ(adm::core::EmulatorOptionDefault("puae_crop"), "disabled");
    EXPECT_EQ(adm::core::EmulatorOptionDefault("puae_crop_mode"), "both");
    EXPECT_EQ(adm::core::EmulatorOptionDefault("puae_crop_delay"), "enabled");
    EXPECT_EQ(adm::core::EmulatorOptionDefault("puae_horizontal_pos"), "auto");
    EXPECT_EQ(adm::core::EmulatorOptionDefault("puae_vertical_pos"), "auto");
}

// A centred crop can start on an odd pixel of a hires frame: half a lores pixel in. The overlays
// map through HOrigin(), which keeps that half; hbase, the whole lores pixel, does not.
TEST(DisplayGeometry, AnOddCropOnAHiresFrameKeepsItsHalfPixel)
{
    adm::AmigaEmulator::DisplayGeometry geom;
    geom.fullW = 720;
    geom.fullH = 287;
    geom.cropX = 41;
    geom.visibleLeftBorder = 200;
    const auto map = adm::core::AmigaScreenMap::Build(geom, 640, 256);
    ASSERT_TRUE(map.valid);
    EXPECT_FLOAT_EQ(map.loresScale, 2.0f);
    EXPECT_FLOAT_EQ(map.HOrigin(), 120.5f);
    EXPECT_EQ(map.hbase, 120);
    EXPECT_FLOAT_EQ(map.hbaseFrac, 0.5f);
    EXPECT_FLOAT_EQ(map.ToU(120.5f), 0.0f);
    // One lores pixel further is two frame pixels into a 640-pixel picture.
    EXPECT_FLOAT_EQ(map.ToU(121.5f), 2.0f / 640.0f);
}

// --- On a real machine ----------------------------------------------------------------------

// `fixedBorder` sets both positions to the core's "Default" border, so the only thing that moves
// the picture is the option under test; otherwise they centre ("Automatic").
std::unique_ptr<adm::AmigaEmulator> BootA500ToInsertDisk(bool fixedBorder)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    // Muted: StartEmpty() opens a real host playback device. See EmulatorWarmResetTest.
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::A500))
        return nullptr;
    if (fixedBorder) {
        emulator->SetUserVariable("puae_horizontal_pos", "0");
        emulator->SetUserVariable("puae_vertical_pos", "0");
    }
    if (!emulator->LoadCore(corePath.string()) || !emulator->StartEmpty())
        return nullptr;
    // KS 1.3's insert-disk screen is up and still by here.
    for (int i = 0; i < 300; ++i)
        emulator->StepOneFrame(false);
    return emulator;
}

struct Picture
{
    std::vector<uint8_t> rgba;
    int w = 0;
    int h = 0;
    adm::AmigaEmulator::DisplayGeometry geom;
    adm::core::AmigaScreenMap map;
    float aspect = 0.0f;

    // The colour at Amiga coordinate (lores x, scanline), through the overlay mapping. False
    // when the coordinate is off this picture.
    bool At(int hpixLores, int line, uint32_t& rgb) const
    {
        const int x = static_cast<int>(std::floor((hpixLores - map.HOrigin()) * map.loresScale));
        const int y = static_cast<int>(std::floor((line - map.vbase) * map.vScale));
        if (x < 0 || y < 0 || x >= w || y >= h)
            return false;
        const uint8_t* p = &rgba[(static_cast<size_t>(y) * w + x) * 4];
        rgb = (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
        return true;
    }
};

// Presents one frame (no GL here, so the emulator keeps it in memory) and reads it back with the
// geometry the core reports for it.
Picture Take(adm::AmigaEmulator& emulator)
{
    Picture pic;
    emulator.StepOneFrame(true);
    if (!emulator.CaptureFrameRGBA(pic.rgba, pic.w, pic.h))
        return pic;
    pic.geom = emulator.GetDisplayGeometry();
    pic.map = adm::core::AmigaScreenMap::Build(pic.geom, pic.w, pic.h);
    pic.aspect = emulator.GetAspectRatio();
    return pic;
}

// Change one option on the running machine and let the picture settle.
Picture Apply(adm::AmigaEmulator& emulator, const char* key, const char* value)
{
    emulator.SetUserVariable(key, value);
    for (int i = 0; i < 60; ++i)
        emulator.StepOneFrame(false);
    return Take(emulator);
}

struct Comparison
{
    int compared = 0;
    int differing = 0;
};

// Every Amiga coordinate both pictures show, compared through each picture's own mapping. The
// screen is still, so if the mapping follows the picture they agree everywhere. `skewLores`
// shifts the second picture's mapping, to prove the comparison can tell.
Comparison Compare(const Picture& a, const Picture& b, int skewLores = 0)
{
    Comparison c;
    for (int line = 0; line < 320; ++line) {
        for (int x = 0; x < 460; ++x) {
            uint32_t ca = 0, cb = 0;
            if (!a.At(x, line, ca) || !b.At(x + skewLores, line, cb))
                continue;
            ++c.compared;
            if (ca != cb)
                ++c.differing;
        }
    }
    return c;
}

TEST(DisplayGeometry, ACropShrinksThePictureAndKeepsItsPixelShape)
{
    auto emulator = BootA500ToInsertDisk(false);
    if (!emulator)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";

    const Picture full = Take(*emulator);
    ASSERT_GT(full.w, 0);
    const Picture cropped = Apply(*emulator, "puae_crop", "medium");
    ASSERT_GT(cropped.w, 0);

    EXPECT_LT(cropped.w, full.w);
    EXPECT_LT(cropped.h, full.h);
    EXPECT_EQ(cropped.geom.fullW, full.geom.fullW) << "a crop does not change the frame drawn";

    // The uncropped picture keeps the shape the window has always drawn a PAL frame at (square
    // lores pixels: 720 x 287 at 720/574), not the core's later 26:25 PAL pixel.
    EXPECT_NEAR(full.aspect, 720.0 / 574.0, 1e-3);

    // The aspect the window draws with follows the picture (SET_GEOMETRY), so a pixel keeps its
    // shape: aspect / (w / h) is the pixel aspect, and that does not change.
    const double fullPar = full.aspect / (double(full.w) / full.h);
    const double croppedPar = cropped.aspect / (double(cropped.w) / cropped.h);
    EXPECT_NEAR(croppedPar, fullPar, 1e-3)
        << "full " << full.w << "x" << full.h << " @" << full.aspect << ", cropped " << cropped.w
        << "x" << cropped.h << " @" << cropped.aspect;

    // And back: the crop taken off again puts the whole frame back at its own aspect.
    const Picture uncropped = Apply(*emulator, "puae_crop", "disabled");
    EXPECT_EQ(uncropped.w, full.w);
    EXPECT_EQ(uncropped.h, full.h);
    EXPECT_FLOAT_EQ(uncropped.aspect, full.aspect);
}

TEST(DisplayGeometry, OverlaysLandOnTheSamePixelsThroughACrop)
{
    // Centred, so the crop takes border off the left and the top too.
    auto emulator = BootA500ToInsertDisk(false);
    if (!emulator)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";

    const Picture full = Take(*emulator);
    const Picture cropped = Apply(*emulator, "puae_crop", "maximum");
    ASSERT_GT(cropped.w, 0);
    ASSERT_TRUE(cropped.geom.cropX > 0 || cropped.geom.cropY > 0) << "nothing was cropped";

    const Comparison same = Compare(full, cropped);
    EXPECT_GT(same.compared, 20000);
    EXPECT_EQ(same.differing, 0) << same.differing << " of " << same.compared << " differ";

    // The comparison can tell a mapping one lores pixel out.
    EXPECT_GT(Compare(full, cropped, 1).differing, 0);
}

TEST(DisplayGeometry, OverlaysFollowAManualPosition)
{
    auto emulator = BootA500ToInsertDisk(true);
    if (!emulator)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";

    const Picture start = Apply(*emulator, "puae_crop", "small");
    const Picture right = Apply(*emulator, "puae_horizontal_pos", "12");
    const Picture down = Apply(*emulator, "puae_vertical_pos", "-8");

    // The picture really moved.
    EXPECT_NE(right.map.hbase, start.map.hbase);
    EXPECT_NE(down.map.vbase, right.map.vbase);

    for (const Picture* moved : {&right, &down}) {
        const Comparison c = Compare(start, *moved);
        EXPECT_GT(c.compared, 20000);
        EXPECT_EQ(c.differing, 0) << c.differing << " of " << c.compared << " differ";
    }
}

} // namespace
