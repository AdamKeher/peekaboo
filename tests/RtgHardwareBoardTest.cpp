#include "core/AmigaEmulator.h"
#include "core/McpAgentTools.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// Core 1.136.0: the emulated hardware graphics cards - gfxboard.c driving the PCem VGA chips -
// next to uaegfx. Each board is checked where the Amiga sees it: its VRAM bank on the Zorro bus
// after Kickstart's autoconfig pass, and, for the Picasso II, its own picture once its Cirrus
// chip is programmed and its monitor switch flipped. No driver is needed for any of this; the
// registers are written from the test, as Picasso96's PicassoII.card would write them.
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

void RunFrames(adm::AmigaEmulator& emu, int frames, bool present = false)
{
    for (int i = 0; i < frames; ++i)
        emu.StepOneFrame(present);
}

// An A1200 with the board and no Fast RAM (the preset's 8 MB Zorro II board would take the
// Zorro II space a Zorro II card needs), booted to Kickstart's insert-disk picture, so autoconfig
// has placed the board. Null when there is no core, or one older than the boards.
std::unique_ptr<adm::AmigaEmulator> BootWithBoard(const std::string& type,
                                                  const std::string& sizeMb)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::A1200))
        return nullptr;
    emulator->SetUserVariable("puae_gfxcard_size", sizeMb);
    emulator->SetUserVariable("puae_gfxcard_type", type);
    emulator->SetUserVariable("puae_fastmem_size", "0");
    if (!emulator->LoadCore(corePath.string()))
        return nullptr;
    if (!emulator->HasRtg() || !adm::core::CoreVersionAtLeast(emulator->GetCoreVersion(), 1, 136))
        return nullptr;
    if (!emulator->StartEmpty())
        return nullptr;
    RunFrames(*emulator, 150);
    return emulator;
}

// For failure messages: every bank the machine has.
std::string RegionNames(const adm::AmigaEmulator& emulator)
{
    std::string out;
    char buf[160];
    for (const auto& region : emulator.GetMemoryRegions()) {
        std::snprintf(buf, sizeof buf, "%s%s@%08x+%x", out.empty() ? "" : ", ", region.name.c_str(),
                      region.amigaAddr, region.size);
        out += buf;
    }
    return out.empty() ? "(none)" : out;
}

bool HasBank(const adm::AmigaEmulator& emulator, uint32_t address, uint32_t size)
{
    for (const auto& region : emulator.GetMemoryRegions())
        if (region.amigaAddr == address && region.size == size)
            return true;
    return false;
}

// A byte written by the CPU, through the debugger: it reaches I/O banks, as the board's
// registers are.
void Poke(adm::AmigaEmulator& emu, uint32_t address, int value)
{
    std::string out;
    char cmd[40];
    std::snprintf(cmd, sizeof(cmd), "W %x %x", address, value);
    emu.ExecuteDebugCommand(cmd, out);
}

// The Picasso II: a Cirrus CL-GD5426, registers at $E90000 (the PC's I/O ports at their PC
// addresses within the bank), VRAM at $200000, and the monitor switch in the register board's
// upper half - $E9A000 to show the card, $E9B000 to give the screen back to the chipset.
constexpr uint32_t kPicassoIo = 0xE90000;
constexpr uint32_t kPicassoVram = 0x200000;
constexpr uint32_t kPicassoSwitchOn = 0xE9A000;
constexpr uint32_t kPicassoSwitchOff = 0xE9B000;

// 640x480, 8 bits a pixel, linear, the standard VGA timing; palette 1 red, 2 green, 3 blue; and
// a 48x8 block at the top left of VRAM in bars of 1, 2 and 3, 16 pixels each.
void ProgramPicassoII(adm::AmigaEmulator& emu)
{
    auto out = [&](int port, int v) { Poke(emu, kPicassoIo + port, v); };
    auto seq = [&](int i, int v) {
        out(0x3c4, i);
        out(0x3c5, v);
    };
    auto crt = [&](int i, int v) {
        out(0x3d4, i);
        out(0x3d5, v);
    };
    auto gdc = [&](int i, int v) {
        out(0x3ce, i);
        out(0x3cf, v);
    };
    seq(0x06, 0x12); // unlock the Cirrus extended registers
    out(0x3c2, 0xe3);
    const int sr[] = {0x03, 0x01, 0x0f, 0x00, 0x0e};
    for (int i = 0; i < 5; ++i)
        seq(i, sr[i]);
    seq(0x07, 0x11); // packed 8 bits a pixel; the linear VRAM window at 1 MB, the board's VRAM
    crt(0x11, 0x00); // unlock CR0-7
    const int cr[] = {0x5f, 0x4f, 0x50, 0x82, 0x54, 0x80, 0x0b, 0x3e, 0x00, 0x40, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0xea, 0x8c, 0xdf, 0x50, 0x00, 0xe7, 0x04, 0xe3, 0xff};
    for (int i = 0; i < 25; ++i)
        crt(i, cr[i]);
    const int gr[] = {0, 0, 0, 0, 0, 0x40, 0x05, 0x0f, 0xff};
    for (int i = 0; i < 9; ++i)
        gdc(i, gr[i]);
    for (int i = 0; i < 16; ++i) { // the attribute palette: identity
        out(0x3c0, i);
        out(0x3c0, i);
    }
    const int ar[] = {0x41, 0x00, 0x0f, 0x00, 0x00};
    for (int i = 0; i < 5; ++i) {
        out(0x3c0, 0x10 + i);
        out(0x3c0, ar[i]);
    }
    out(0x3c0, 0x20); // video on
    out(0x3c8, 0);
    const int pal[][3] = {{0, 0, 0}, {63, 0, 0}, {0, 63, 0}, {0, 0, 63}};
    for (const auto& c : pal)
        for (int k : c)
            out(0x3c9, k);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 48; ++x)
            Poke(emu, kPicassoVram + y * 640 + x, 1 + x / 16);
}

// Steps up to `limit` frames until the RTG screen is (or is no longer) up.
bool RunUntilRtg(adm::AmigaEmulator& emu, bool active, int limit)
{
    for (int i = 0; i < limit; ++i) {
        emu.StepOneFrame(true);
        if (emu.GetRtgState().active == active)
            return true;
    }
    return false;
}

struct Rgb
{
    int r, g, b;
};

Rgb PixelAt(const std::vector<uint8_t>& rgba, int width, int x, int y)
{
    const size_t o = (static_cast<size_t>(y) * width + x) * 4;
    return {rgba[o], rgba[o + 1], rgba[o + 2]};
}

} // namespace

// Every PCem chip family the core builds, Zorro II and Zorro III, lands where autoconfig puts its
// bus, with the VRAM its board has - before anything is drawn, with no driver, and with the
// chipset still showing the picture.
TEST(RtgHardwareBoard, EachChipFamilyIsFittedWhereItsBusPutsIt)
{
    struct Case
    {
        const char* type;
        uint32_t address;
        uint32_t vram;
    };
    const Case cases[] = {
        {"PicassoII", 0x00200000, 2u << 20},        // CL-GD5426, Zorro II; 2 MB is its maximum
        {"Visiona", 0x00200000, 4u << 20},          // Inmos G300, Zorro II
        {"Domino", 0x00200000, 1u << 20},           // ET4000, Zorro II
        {"OmnibusET4000W32", 0x00200000, 1u << 20}, // ET4000/W32, Zorro II
        {"PiccoloSD64_Z3", 0x40000000, 4u << 20},   // CL-GD5434, Zorro III
        {"CV64_Z3", 0x40000000, 4u << 20},          // S3 Trio64, Zorro III
        {"CV643D_Z3", 0x44000000, 4u << 20},        // S3 ViRGE: VRAM 64 MB into its space
        {"Retina_Z3", 0x40000000, 4u << 20},        // NCR 77C32BLT
        {"RainbowIII", 0x40000000, 4u << 20},       // Inmos G364
    };
    for (const auto& c : cases) {
        auto emu = BootWithBoard(c.type, "4");
        if (!emu)
            GTEST_SKIP() << "core missing or older than 1.136.0";
        const auto state = emu->GetRtgState();
        EXPECT_FALSE(state.active) << c.type;
        EXPECT_TRUE(HasBank(*emu, c.address, c.vram))
            << c.type << ": want VRAM at $" << std::hex << c.address << " + $" << c.vram
            << "; banks: " << RegionNames(*emu);
    }
}

// The full round trip on a Picasso II: programmed, it shows nothing until its switch flips; then
// the front end gets the card's 640x480 picture, VRAM's pixels through its palette; and the
// switch the other way gives the screen back to the chipset at the size it had.
TEST(RtgHardwareBoard, APicassoIiShowsItsOwnPictureWhileItsSwitchIsOn)
{
    auto emu = BootWithBoard("PicassoII", "2");
    if (!emu)
        GTEST_SKIP() << "core missing or older than 1.136.0";
    const unsigned chipsetWidth = emu->GetWidth();
    const unsigned chipsetHeight = emu->GetHeight();

    ProgramPicassoII(*emu);
    RunFrames(*emu, 40, true); // longer than the switch delay: nothing to switch yet
    EXPECT_FALSE(emu->GetRtgState().active) << "the card took the screen before its switch";
    EXPECT_EQ(emu->GetWidth(), chipsetWidth);
    EXPECT_EQ(emu->GetHeight(), chipsetHeight);

    Poke(*emu, kPicassoSwitchOn, 0);
    ASSERT_TRUE(RunUntilRtg(*emu, true, 100)) << "the switch never handed the card the screen";
    // The frame the switch lands on can still be the chipset's; the next is the card's.
    RunFrames(*emu, 2, true);
    const auto state = emu->GetRtgState();
    EXPECT_EQ(state.width, 640u);
    EXPECT_EQ(state.height, 480u);
    ASSERT_EQ(emu->GetWidth(), 640u) << "the front end was not given the card's mode";
    ASSERT_EQ(emu->GetHeight(), 480u);

    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    ASSERT_TRUE(emu->CaptureFrameRGBA(rgba, w, h));
    ASSERT_EQ(w, 640);
    ASSERT_EQ(h, 480);
    // The DAC is 6 bits a gun, which WinUAE widens to the full byte: 63 comes out as $FF (PuAE's
    // shift gave $FC).
    for (int y : {0, 7}) {
        for (int x : {0, 15}) {
            const Rgb p = PixelAt(rgba, w, x, y);
            EXPECT_TRUE(p.r == 0xff && p.g == 0 && p.b == 0) << "red at " << x << "," << y;
        }
        for (int x : {16, 31}) {
            const Rgb p = PixelAt(rgba, w, x, y);
            EXPECT_TRUE(p.r == 0 && p.g == 0xff && p.b == 0) << "green at " << x << "," << y;
        }
        for (int x : {32, 47}) {
            const Rgb p = PixelAt(rgba, w, x, y);
            EXPECT_TRUE(p.r == 0 && p.g == 0 && p.b == 0xff) << "blue at " << x << "," << y;
        }
    }
    for (auto [x, y] : {std::pair{48, 0}, std::pair{0, 8}, std::pair{639, 479}}) {
        const Rgb p = PixelAt(rgba, w, x, y);
        EXPECT_TRUE(p.r == 0 && p.g == 0 && p.b == 0) << "black at " << x << "," << y;
    }

    Poke(*emu, kPicassoSwitchOff, 0);
    ASSERT_TRUE(RunUntilRtg(*emu, false, 100)) << "the switch never gave the screen back";
    RunFrames(*emu, 5, true);
    EXPECT_EQ(emu->GetWidth(), chipsetWidth);
    EXPECT_EQ(emu->GetHeight(), chipsetHeight);
}

// A card's screen has square pixels, and the core announces no picture for it: the last one it
// announced is the chipset's. That one's shape was put against the card's frame, so a Workbench on
// the card was drawn at about half its height once anything had made the chipset announce a picture
// (a laced screen, a demo, a crop). The crop here is only the quickest way to an announcement.
TEST(RtgHardwareBoard, TheCardsScreenHasSquarePixelsWhateverTheChipsetAnnounced)
{
    auto emu = BootWithBoard("PicassoII", "2");
    if (!emu)
        GTEST_SKIP() << "core missing or older than 1.136.0";
    const float chipset = emu->GetAspectRatio();
    emu->SetUserVariable("puae_crop", "small");
    RunFrames(*emu, 30, true);
    ASSERT_GT(std::abs(emu->GetAspectRatio() - chipset), 0.001f)
        << "the crop announced no picture: nothing would be tested";
    emu->SetUserVariable("puae_crop", "disabled");
    RunFrames(*emu, 30, true);
    ASSERT_NEAR(emu->GetAspectRatio(), chipset, 0.001f);

    // Every frame through both switches: the shape is the chipset's or the card's, never one's
    // picture against the other's frame.
    constexpr float kCard = 640.0f / 480.0f;
    const auto stepUntil = [&](bool active) {
        for (int i = 0; i < 100; ++i) {
            emu->StepOneFrame(true);
            const float aspect = emu->GetAspectRatio();
            const bool cardsFrame = emu->GetWidth() == 640 && emu->GetHeight() == 480;
            EXPECT_NEAR(aspect, cardsFrame ? kCard : chipset, 0.001f)
                << "frame " << i << " of the switch " << (active ? "on" : "off") << ", "
                << emu->GetWidth() << "x" << emu->GetHeight();
            if (emu->GetRtgState().active == active && cardsFrame == active)
                return true;
        }
        return false;
    };
    ProgramPicassoII(*emu);
    Poke(*emu, kPicassoSwitchOn, 0);
    ASSERT_TRUE(stepUntil(true)) << "the switch never handed the card the screen";
    RunFrames(*emu, 5, true);
    EXPECT_NEAR(emu->GetAspectRatio(), kCard, 0.001f);

    Poke(*emu, kPicassoSwitchOff, 0);
    ASSERT_TRUE(stepUntil(false)) << "the switch never gave the screen back";
    RunFrames(*emu, 5, true);
    EXPECT_NEAR(emu->GetAspectRatio(), chipset, 0.001f);
}
