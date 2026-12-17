#include "core/AmigaEmulator.h"
#include "core/AmigaScreenMap.h"
#include "core/FrameHistory.h"
#include "core/InputConfig.h"
#include "core/McpToolHandler.h"
#include "core/PortDeviceInput.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

// The analog joystick and the light pen on a real machine, read back from the chips: the pot
// counters (POT1DAT) an analog stick charges, the beam position the light pen latches into
// VPOSR / VHPOSR, and the trigger each device's port sees. Nothing on the Amiga side runs: the
// test turns the OS's interrupts and the copper off and pokes the registers a program would.
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "puae_libretro.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "puae_libretro.dylib";
#else
constexpr const char* kCoreName = "puae_libretro.so";
#endif

constexpr uint32_t kVposr = 0x004;
constexpr uint32_t kVhposr = 0x006;
constexpr uint32_t kJoy0Dat = 0x00A;
constexpr uint32_t kJoy1Dat = 0x00C;
constexpr uint32_t kPot0Dat = 0x012;
constexpr uint32_t kPot1Dat = 0x014;
constexpr uint32_t kPotgor = 0x016;

std::unique_ptr<adm::AmigaEmulator> BootA500()
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::A500))
        return nullptr;
    if (!emulator->LoadCore(corePath.string()) || !emulator->StartEmpty())
        return nullptr;
    for (int i = 0; i < 60; ++i)
        emulator->StepOneFrame(false);
    return emulator;
}

uint16_t Reg(adm::AmigaEmulator& emu, uint32_t offset)
{
    uint16_t v = 0xFFFF;
    EXPECT_TRUE(emu.ReadCustomRegisterWord(offset, v));
    return v;
}

void Poke(adm::AmigaEmulator& emu, uint32_t offset, uint16_t value)
{
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF000 + offset, value));
}

void SetDevice(adm::AmigaEmulator& emu, adm::core::PortDevice device)
{
    auto cfg = adm::core::InputConfig::Defaults();
    cfg.portDevices[1] = device;
    emu.SetInputConfig(cfg);
}

// Keeps Kickstart's own display and interrupts from writing BPLCON0 and POTGO under the test.
// Kickstart puts its insert-disk screen up (and the copper back on) a few seconds in, so this
// lets it get there first, and PenAt repeats the pokes every frame.
void QuietMachine(adm::AmigaEmulator& emu, bool settle = false)
{
    for (int i = 0; settle && i < 250; ++i)
        emu.StepOneFrame(false);
    Poke(emu, 0x09A, 0x7FFF); // INTENA: everything off
    Poke(emu, 0x096, 0x0080); // DMACON: copper off
}

struct Beam
{
    int line = 0;
    int hpos = 0;
};

Beam ReadBeam(adm::AmigaEmulator& emu)
{
    const uint16_t vposr = Reg(emu, kVposr);
    const uint16_t vhposr = Reg(emu, kVhposr);
    return {((vposr & 7) << 8) | (vhposr >> 8), vhposr & 0xFF};
}

// Points the pen at a picture pixel, gives the core the frames it needs to see it (the pen is
// placed at the end of one frame, worked out at the end of the next and latched in the one
// after), and reads the latch.
Beam PenAt(adm::AmigaEmulator& emu, int x, int y)
{
    emu.SetInjectedLightPen(adm::core::PenFromPixel(x, y, static_cast<int>(emu.GetWidth()),
                                                    static_cast<int>(emu.GetHeight())),
                            std::nullopt);
    for (int i = 0; i < 4; ++i) {
        // Kickstart turns the copper back on a few seconds in, and its list clears LPEN.
        QuietMachine(emu);
        // As a program's copper list would: the light pen latch on, every frame.
        Poke(emu, 0x100, 0x0208); // BPLCON0: LPEN
        emu.StepOneFrame(false);
    }
    return ReadBeam(emu);
}

// What a frame left in the registers the port devices reach.
struct PortRegisters
{
    uint16_t vposr = 0, vhposr = 0, joy0dat = 0, joy1dat = 0, pot0dat = 0, pot1dat = 0, potgor = 0;
    bool operator==(const PortRegisters&) const = default;
};

PortRegisters ReadPorts(adm::AmigaEmulator& emu)
{
    return {Reg(emu, kVposr),   Reg(emu, kVhposr),  Reg(emu, kJoy0Dat), Reg(emu, kJoy1Dat),
            Reg(emu, kPot0Dat), Reg(emu, kPot1Dat), Reg(emu, kPotgor)};
}

std::string Describe(const PortRegisters& r)
{
    char buf[96];
    std::snprintf(buf, sizeof buf,
                  "VPOSR %04X VHPOSR %04X JOY0 %04X JOY1 %04X POT0 %04X POT1 %04X "
                  "POTGOR %04X",
                  r.vposr, r.vhposr, r.joy0dat, r.joy1dat, r.pot0dat, r.pot1dat, r.potgor);
    return buf;
}

// Records `frames` frames as FrameTimeline does - each frame's save state (the core's vpos-0
// capture, where a restore lands) with the input it ran on - while `drive` injects frame i's
// pen and sticks and `program` pokes what a program would before each frame. Then rewinds to the
// first recorded frame and replays the rest through the codec (Serialize / Deserialize), every
// frame fed its recorded input, as a timeline seek or play does. Returns the registers after
// each frame, live and replayed.
struct RecordAndReplay
{
    std::vector<PortRegisters> live;
    std::vector<PortRegisters> replayed;
    // The same replay with the sticks and pen stripped from every frame's input, as a version 1
    // recording would have it.
    std::vector<PortRegisters> withoutPortInput;
};

RecordAndReplay RunRecordAndReplay(adm::AmigaEmulator& emu, int frames,
                                   const std::function<void(int)>& drive,
                                   const std::function<void()>& program)
{
    RecordAndReplay out;
    emu.SetInputCaptureEnabled(true);
    emu.SetStateCaptureEnabled(true);
    adm::core::FrameHistory history;
    history.SetEnabled(true);
    history.SetKeyframeInterval(8);
    history.SetBudgetBytes(size_t{256} * 1024 * 1024);

    std::vector<uint8_t> state;
    program();
    emu.StepOneFrame(false);
    EXPECT_TRUE(emu.SaveStateForRestoreInto(state));
    EXPECT_TRUE(history.Record(emu.GetTotalFrameCount(), state, emu.LastFrameInput()));
    for (int i = 0; i < frames; ++i) {
        drive(i);
        program();
        emu.StepOneFrame(false);
        out.live.push_back(ReadPorts(emu));
        EXPECT_TRUE(emu.SaveStateForRestoreInto(state));
        EXPECT_TRUE(history.Record(emu.GetTotalFrameCount(), state, emu.LastFrameInput()));
    }

    const std::vector<uint8_t> stream = history.Serialize();
    adm::core::FrameHistory restored;
    EXPECT_TRUE(restored.Deserialize(stream.data(), stream.size(), state.size()));
    uint64_t first = 0, last = 0;
    EXPECT_TRUE(restored.Range(first, last));
    EXPECT_EQ(last - first, static_cast<uint64_t>(frames));

    for (bool strip : {false, true}) {
        // Nothing injected any more, and the host pen and sticks somewhere else: only the
        // recording can put back what the frames saw.
        for (int port = 0; port < 2; ++port) {
            emu.ClearInjectedAnalog(port);
            for (int axis = 0; axis < adm::AmigaEmulator::kAnalogAxes; ++axis)
                emu.SetInjectedAnalogAxis(port, axis, -9000);
        }
        emu.SetInjectedLightPen(adm::core::PenPoint{0.9, 0.1, true}, true);

        EXPECT_TRUE(emu.LoadState(restored.Reconstruct(first)));
        emu.SetTotalFrameCount(first);
        emu.BeginInputReplay();
        auto& sink = strip ? out.withoutPortInput : out.replayed;
        for (uint64_t f = first + 1; f <= last; ++f) {
            adm::core::FrameInput in;
            EXPECT_TRUE(restored.GetInput(f, in));
            if (strip) {
                in.analog[0][0] = in.analog[0][1] = in.analog[0][2] = in.analog[0][3] = 0;
                in.analog[1][0] = in.analog[1][1] = in.analog[1][2] = in.analog[1][3] = 0;
                in.pen.reset();
            }
            emu.SetReplayInput(in);
            program();
            emu.StepOneFrame(false);
            sink.push_back(ReadPorts(emu));
        }
        emu.EndInputReplay();
        // What was injected before the replay is injected again after it.
        EXPECT_EQ(emu.GetAnalogAxis(0, 1), -9000);
        EXPECT_TRUE(emu.IsLightPenPositionInjected());
    }
    return out;
}

} // namespace

TEST(PortDeviceRegisters, AnAnalogStickChargesThePotCounters)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    QuietMachine(*emu, true);
    SetDevice(*emu, adm::core::PortDevice::Analog);
    EXPECT_EQ(emu->GetPortDevice(1), adm::core::PortDevice::Analog);

    // A few frames of counting from a POTGO start each, as a program reading paddles does it.
    auto pots = [&](double x, double y) {
        emu->SetInjectedAnalogAxis(1, 0, adm::core::AnalogAxisFromUnit(x));
        emu->SetInjectedAnalogAxis(1, 1, adm::core::AnalogAxisFromUnit(y));
        uint16_t v = 0;
        for (int i = 0; i < 4; ++i) {
            Poke(*emu, 0x034, 0x0001); // POTGO: START
            emu->StepOneFrame(false);
            v = Reg(*emu, kPot1Dat);
        }
        return v;
    };
    // UAE wires a stick's horizontal to the pin 9 counter (POT1DAT's high byte) and its
    // vertical to pin 5 (the low byte).
    const uint16_t left = pots(-1.0, -1.0);
    const uint16_t middle = pots(0.5, -1.0);
    const uint16_t right = pots(1.0, -1.0);
    const uint16_t down = pots(1.0, 1.0);
    std::printf("POT1DAT left %04X x+0.5 %04X right %04X right+down %04X\n", left, middle, right,
                down);
    EXPECT_LT(left >> 8, middle >> 8);
    EXPECT_LT(middle >> 8, right >> 8);
    EXPECT_EQ(left & 0xFF, right & 0xFF) << "the vertical counter moved with x";
    EXPECT_LT(right & 0xFF, down & 0xFF);
    EXPECT_EQ(right >> 8, down >> 8) << "the horizontal counter moved with y";
}

// An analog joystick in port 0, the mouse port, charges POT0DAT. Before core 1.130.0 (patch 1670)
// it read $0A0A whatever the stick did: PuAE's libretro mouse mapped its second and third buttons
// onto port 0's pot lines (libretro-glue.c input_get_default_mouse), so UAE counted both as
// digital button lines and stopped every count at 10 (inputdevice.c cap_check). Now the mouse
// maps nothing while an analog joystick holds the port.
TEST(PortDeviceRegisters, AnAnalogStickInPort0ChargesPot0dat)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    QuietMachine(*emu, true);
    ASSERT_TRUE(adm::core::PortDeviceAllowed(0, adm::core::PortDevice::Analog));
    auto cfg = adm::core::InputConfig::Defaults();
    cfg.portDevices[0] = adm::core::PortDevice::Analog;
    emu->SetInputConfig(cfg);
    EXPECT_EQ(emu->GetPortDevice(0), adm::core::PortDevice::Analog);
    for (int i = 0; i < 6; ++i)
        emu->StepOneFrame(false);

    std::vector<uint16_t> seen;
    for (double x : {-1.0, -0.5, 0.5, 1.0}) {
        emu->SetInjectedAnalogAxis(0, 0, adm::core::AnalogAxisFromUnit(x));
        emu->SetInjectedAnalogAxis(0, 1, adm::core::AnalogAxisFromUnit(-x));
        uint16_t v = 0;
        for (int i = 0; i < 4; ++i) {
            QuietMachine(*emu);
            Poke(*emu, 0x034, 0x0001); // POTGO: START
            emu->StepOneFrame(false);
            v = Reg(*emu, kPot0Dat);
        }
        seen.push_back(v);
    }
    std::printf("POT0DAT with port 0's stick at -1, -0.5, 0.5, 1: %04X %04X %04X %04X\n", seen[0],
                seen[1], seen[2], seen[3]);
    // x from left to right with y the other way: the high byte (x) rises, the low byte falls.
    for (size_t i = 0; i < seen.size(); ++i) {
        EXPECT_NE(seen[i], 0x0A0A) << "the mouse took port 0's pot lines again";
        if (i == 0)
            continue;
        EXPECT_GT(seen[i] >> 8, seen[i - 1] >> 8) << "x did not move the high byte";
        EXPECT_LT(seen[i] & 0xFF, seen[i - 1] & 0xFF) << "y did not move the low byte";
    }

    // The host mouse moving and clicking does not take the port back. A mouse event marks the
    // port a mouse port, which stops its counts at 10; a deflected stick clears that every frame,
    // so this centres it first (a centred stick sends nothing: the counters keep their value).
    emu->SetInjectedAnalogAxis(0, 0, 0);
    emu->SetInjectedAnalogAxis(0, 1, 0);
    auto readPot0 = [&]() {
        uint16_t v = 0;
        for (int i = 0; i < 4; ++i) {
            QuietMachine(*emu);
            Poke(*emu, 0x034, 0x0001); // POTGO: START
            emu->StepOneFrame(false);
            v = Reg(*emu, kPot0Dat);
        }
        return v;
    };
    const uint16_t centred = readPot0();
    EXPECT_NE(centred, 0x0A0A);
    for (int i = 0; i < 4; ++i) {
        emu->SetMouseState(static_cast<int16_t>(12 + i), static_cast<int16_t>(-7), i % 2 == 0,
                           i % 2 == 1, false);
        emu->StepOneFrame(false);
    }
    emu->SetMouseState(0, 0, false, false, false);
    const uint16_t after = readPot0();
    std::printf("POT0DAT centred %04X, after the host mouse moved %04X\n", centred, after);
    EXPECT_EQ(after, centred) << "a host mouse move or click took port 0's pot lines";
}

TEST(PortDeviceRegisters, TheLightPenLatchesTheBeamWhereItPoints)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    QuietMachine(*emu, true);
    SetDevice(*emu, adm::core::PortDevice::LightPen);
    Poke(*emu, 0x034, 0x0000); // POTGO: see the note on pen #2 in set_lightpen

    const int w = static_cast<int>(emu->GetWidth());
    const int h = static_cast<int>(emu->GetHeight());
    ASSERT_GT(w, 0);
    const auto map = adm::core::AmigaScreenMap::Build(emu->GetDisplayGeometry(), w, h);
    ASSERT_TRUE(map.valid);
    std::printf("frame %dx%d loresScale %.0f vScale %.0f origin %.2f vbase %d\n", w, h,
                map.loresScale, map.vScale, map.HOrigin(), map.vbase);

    // Where UAE latches a pen on picture pixel (x, y): one line below the pixel's own, and the
    // pixel's lores column halved, plus 30 - its calibration, which these pin down.
    auto expected = [&](int x, int y) {
        const double lores = map.HOrigin() + x / map.loresScale;
        return Beam{map.vbase + static_cast<int>(y / map.vScale) + 1,
                    static_cast<int>(std::floor(lores / 2)) + 30};
    };
    const int x0 = w / 2, y0 = h / 2;
    for (int dx = 0; dx < 4 * static_cast<int>(map.loresScale) + 2; ++dx) {
        const Beam got = PenAt(*emu, x0 + dx, y0);
        const Beam want = expected(x0 + dx, y0);
        EXPECT_EQ(got.line, want.line) << "x " << x0 + dx;
        EXPECT_EQ(got.hpos, want.hpos) << "x " << x0 + dx;
    }
    // Across the picture. Right of about hpos $E3 (x 580 here) the latch lands on the next
    // line with an hpos past the line's end: UAE's +30 runs off the right of the line.
    for (int y = 4; y < h; y += 40) {
        for (int x = 8; x < w; x += 96) {
            const Beam got = PenAt(*emu, x, y);
            Beam want = expected(x, y);
            if (want.hpos > 0xE3)
                ++want.line;
            EXPECT_EQ(got.line, want.line) << x << "," << y;
            EXPECT_EQ(got.hpos, want.hpos) << x << "," << y;
        }
    }
}

TEST(PortDeviceRegisters, ThePenSurvivesOptionChangesAndAFastMouse)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    QuietMachine(*emu, true);
    // A user who runs the mouse fast: the pen pins the speed while it is plugged in, so its
    // activation step stays the one AmigaEmulator allows for.
    emu->SetSessionVariable("puae_mouse_speed", "300");
    for (int i = 0; i < 3; ++i)
        emu->StepOneFrame(false);
    SetDevice(*emu, adm::core::PortDevice::LightPen);
    EXPECT_EQ(emu->ResolveCoreVariable("puae_mouse_speed"), "100");
    Poke(*emu, 0x034, 0x0000);
    const int w = static_cast<int>(emu->GetWidth());
    const int h = static_cast<int>(emu->GetHeight());
    const Beam first = PenAt(*emu, w / 3, h / 3);

    // Any option change makes the core re-read them all, and a re-plug reconfigures its input.
    emu->SetSessionVariable("puae_mouse_speed", "200");
    for (int i = 0; i < 3; ++i)
        emu->StepOneFrame(false);
    EXPECT_EQ(PenAt(*emu, w / 3, h / 3).line, first.line);
    SetDevice(*emu, adm::core::PortDevice::Default);
    SetDevice(*emu, adm::core::PortDevice::LightGun);
    const Beam again = PenAt(*emu, w / 3, h / 3);
    EXPECT_EQ(again.line, first.line);
    EXPECT_EQ(again.hpos, first.hpos);

    // Unplugged, the user's speed is back.
    SetDevice(*emu, adm::core::PortDevice::Default);
    EXPECT_EQ(emu->ResolveCoreVariable("puae_mouse_speed"), "200");
}

TEST(PortDeviceRegisters, TheLightPensSwitchIsPotgorBit12)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    QuietMachine(*emu, true);
    Poke(*emu, 0x034, 0x0000); // POTGO: every pot pin an input
    SetDevice(*emu, adm::core::PortDevice::LightPen);
    auto pull = [&](bool down) {
        emu->SetInjectedLightPen(std::nullopt, down);
        for (int i = 0; i < 3; ++i)
            emu->StepOneFrame(false);
    };
    // Pin 5 of port 1: POTGOR's DATRX, low while pressed.
    for (int round = 0; round < 2; ++round) {
        pull(false);
        EXPECT_NE(Reg(*emu, kPotgor) & 0x1000, 0);
        pull(true);
        EXPECT_EQ(Reg(*emu, kPotgor) & 0x1000, 0);
    }
    pull(false);
    EXPECT_NE(Reg(*emu, kPotgor) & 0x1000, 0);
    EXPECT_EQ(Reg(*emu, kJoy1Dat), 0x0000) << "the pen's switch is not a joystick line";
}

TEST(PortDeviceRegisters, TheLightgunsTriggerIsPort1Left)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    QuietMachine(*emu, true);
    SetDevice(*emu, adm::core::PortDevice::LightGun);
    for (int i = 0; i < 6; ++i) // the core takes a few frames to rewire the port
        emu->StepOneFrame(false);
    auto pull = [&](bool down) {
        emu->SetInjectedLightPen(std::nullopt, down);
        for (int i = 0; i < 3; ++i)
            emu->StepOneFrame(false);
        return Reg(*emu, kJoy1Dat);
    };
    // Left on a joystick is JOY1DAT bits 9 and 8 both set (bit 9 left, 9 xor 8 up).
    std::printf("gun JOY1DAT:");
    uint16_t v[8];
    for (int i = 0; i < 8; ++i) {
        v[i] = pull(i % 2 == 0);
        std::printf(" %04X", v[i]);
    }
    std::printf("\n");
    EXPECT_EQ(v[0] & 0x0303, 0x0300) << "the first pull";
    // PuAE marks port 1 a mouse port the moment the trigger goes down (retro_mouse_button), and
    // UAE's per-frame mouse speed limit then mangles the counter wrap as that first pull lets go:
    // JOY1DAT is left at $87xx, still reading as held, until the second pull lets go. Every
    // pull after that reads true.
    EXPECT_EQ(v[1] & 0x0303, 0x0300) << "the core's first-release glitch is gone: update this";
    EXPECT_EQ(v[2] & 0x0303, 0x0300);
    for (int i = 3; i < 8; ++i)
        EXPECT_EQ(v[i] & 0x0303, i % 2 == 0 ? 0x0300 : 0x0000) << "pull " << i;
}

TEST(PortDeviceRegisters, ScheduledPenAndStickWaitForTheirFrame)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    SetDevice(*emu, adm::core::PortDevice::LightPen);

    const uint64_t now = emu->GetTotalFrameCount();
    adm::AmigaEmulator::ScheduledInput pen;
    pen.kind = adm::AmigaEmulator::ScheduledInput::Kind::LightPen;
    pen.frame = now + 3;
    pen.penPoint = adm::core::PenFromPixel(10, 20, 720, 576);
    pen.penTrigger = true;
    emu->ScheduleInput(pen);
    adm::AmigaEmulator::ScheduledInput stick;
    stick.kind = adm::AmigaEmulator::ScheduledInput::Kind::Analog;
    stick.frame = now + 5;
    stick.port = 0;
    stick.analog[3] = -1234;
    emu->ScheduleInput(stick);
    ASSERT_EQ(emu->GetScheduledInput().size(), 2u);

    emu->StepOneFrame(false);
    EXPECT_FALSE(emu->IsLightPenPositionInjected());
    while (emu->GetTotalFrameCount() < now + 4)
        emu->StepOneFrame(false);
    EXPECT_TRUE(emu->IsLightPenPositionInjected());
    EXPECT_TRUE(emu->GetLightPen().trigger);
    EXPECT_EQ(adm::core::PenPixel(emu->GetLightPen().point.u, 720), 10);
    EXPECT_FALSE(emu->IsAnalogAxisInjected(0, 3));
    while (emu->GetTotalFrameCount() < now + 6)
        emu->StepOneFrame(false);
    EXPECT_EQ(emu->GetAnalogAxis(0, 3), -1234);
    EXPECT_TRUE(emu->GetScheduledInput().empty());

    // A release lets the host back in, axis by axis and for the pen.
    emu->ClearInjectedAnalog(0);
    EXPECT_EQ(emu->GetAnalogAxis(0, 3), 0);
    adm::AmigaEmulator::ScheduledInput release;
    release.kind = adm::AmigaEmulator::ScheduledInput::Kind::LightPen;
    release.releaseAll = true;
    emu->ScheduleInput(release);
    EXPECT_FALSE(emu->IsLightPenPositionInjected());
    EXPECT_FALSE(emu->GetLightPen().trigger);

    // A device change away from the pen drops what was injected into it.
    emu->SetInjectedLightPen(adm::core::PenFromPixel(1, 1, 720, 576), true);
    SetDevice(*emu, adm::core::PortDevice::Default);
    EXPECT_FALSE(emu->IsLightPenPositionInjected());
}

// The MCP verbs end to end, through the handler the server uses: configure_input plugs the
// device in, set_lightpen / set_analog drive it now or at a frame, scheduled_input lists what
// waits, and the pen lands where a direct injection puts it.
TEST(PortDeviceRegisters, McpVerbsDriveThePenAndTheStick)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    QuietMachine(*emu, true);
    Poke(*emu, 0x034, 0x0000);
    adm::core::McpHost host;
    host.appVersion = "test";
    host.emulator = [&]() -> adm::AmigaEmulator* { return emu.get(); };
    adm::core::McpToolHandler handler(std::move(host));
    using nlohmann::json;

    std::vector<std::string> names;
    for (const auto& t : handler.Manifest())
        names.push_back(t.value("name", std::string{}));
    EXPECT_NE(std::find(names.begin(), names.end(), "set_lightpen"), names.end());
    EXPECT_NE(std::find(names.begin(), names.end(), "set_analog"), names.end());

    json r = handler.Handle("set_lightpen", json{{"x", 10}, {"y", 10}});
    ASSERT_TRUE(r.contains("error"));
    EXPECT_NE(r["error"].get<std::string>().find("configure_input"), std::string::npos);

    r = handler.Handle("configure_input",
                       json{{"config", {{"portDevices", {{"port1", "Light pen"}}}}}});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    EXPECT_EQ(r["config"]["portDevices"]["port1"], "Light pen");
    EXPECT_TRUE(emu->HasLightPen());
    r = handler.Handle("configure_input",
                       json{{"config", {{"portDevices", {{"port0", "Lightgun"}}}}}});
    ASSERT_TRUE(r.contains("error"));

    const int w = static_cast<int>(emu->GetWidth());
    const int h = static_cast<int>(emu->GetHeight());
    r = handler.Handle("set_lightpen", json{{"x", w / 4}, {"y", h / 4}});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    EXPECT_EQ(r["pen"]["x"], w / 4);
    EXPECT_EQ(r["pen"]["y"], h / 4);
    EXPECT_TRUE(r["pen"]["injected"]["position"].get<bool>());
    EXPECT_EQ(r["device"], "Light pen");
    const Beam viaDirect = PenAt(*emu, w / 4, h / 4);
    PenAt(*emu, 5, 5);
    handler.Handle("set_lightpen", json{{"x", w / 4}, {"y", h / 4}});
    for (int i = 0; i < 4; ++i) {
        QuietMachine(*emu);
        Poke(*emu, 0x100, 0x0208);
        emu->StepOneFrame(false);
    }
    const Beam viaMcp = ReadBeam(*emu);
    EXPECT_EQ(viaMcp.line, viaDirect.line);
    EXPECT_EQ(viaMcp.hpos, viaDirect.hpos);

    // Off the picture: clamped, and said so.
    r = handler.Handle("set_lightpen", json{{"x", -20}, {"y", 9999}});
    EXPECT_TRUE(r.value("clamped", false));
    EXPECT_EQ(r["pen"]["x"], 0);
    EXPECT_EQ(r["pen"]["y"], h - 1);

    // Scheduled: listed with its frame, applied when the frame comes.
    const uint64_t at = emu->GetTotalFrameCount() + 3;
    r = handler.Handle("set_lightpen", json{{"trigger", true}, {"atFrame", at}});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    EXPECT_EQ(r["atFrame"], at);
    EXPECT_TRUE(r["changes"]["trigger"].get<bool>());
    EXPECT_FALSE(r["pen"]["trigger"].get<bool>());
    r = handler.Handle("set_analog", json{{"port", 0}, {"rightX", -0.5}, {"atFrame", at + 1}});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    r = handler.Handle("scheduled_input", json::object());
    ASSERT_EQ(r["input"].size(), 2u) << r.dump();
    EXPECT_EQ(r["input"][0]["kind"], "set_lightpen");
    EXPECT_EQ(r["input"][0]["atFrame"], at);
    EXPECT_EQ(r["input"][1]["kind"], "set_analog");
    EXPECT_EQ(r["input"][1]["port"], 0);
    EXPECT_DOUBLE_EQ(r["input"][1]["changes"]["rightX"].get<double>(), -0.5);
    while (emu->GetTotalFrameCount() <= at + 1)
        emu->StepOneFrame(false);
    EXPECT_TRUE(emu->GetLightPen().trigger);
    EXPECT_EQ(emu->GetAnalogAxis(0, 2), adm::core::AnalogAxisFromUnit(-0.5));

    // A stick nothing reads says so; on an analog port it reaches POT1DAT's high byte.
    r = handler.Handle("set_analog", json{{"x", 1}});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    EXPECT_TRUE(r.contains("note"));
    EXPECT_DOUBLE_EQ(r["axes"]["x"].get<double>(), 1.0);
    handler.Handle("configure_input",
                   json{{"config", {{"portDevices", {{"port1", "Analog joystick"}}}}}});
    EXPECT_FALSE(emu->HasLightPen());
    uint16_t low = 0, high = 0;
    for (double x : {-1.0, 1.0}) {
        r = handler.Handle("set_analog", json{{"x", x}, {"y", -1}});
        EXPECT_FALSE(r.contains("note")) << r.dump();
        EXPECT_EQ(r["potRegister"], "POT1DAT ($DFF014)");
        for (int i = 0; i < 4; ++i) {
            Poke(*emu, 0x034, 0x0001);
            emu->StepOneFrame(false);
        }
        (x < 0 ? low : high) = Reg(*emu, kPot1Dat);
    }
    EXPECT_LT(low >> 8, high >> 8);
    r = handler.Handle("set_analog", json{{"release", true}});
    EXPECT_FALSE(r["injected"]["x"].get<bool>());

    // The analog stick mouse reaches the core as its own options.
    EXPECT_EQ(emu->ResolveCoreVariable("puae_analogmouse"), "disabled");
    r = handler.Handle(
        "configure_input",
        json{{"config",
              {{"portDevices", {{"port1", "Default"}}},
               {"analogMouse", {{"stick", "Both"}, {"deadzone", 15}, {"speed", 150}}}}}});
    ASSERT_FALSE(r.contains("error")) << r.dump();
    EXPECT_EQ(emu->ResolveCoreVariable("puae_analogmouse"), "both");
    EXPECT_EQ(emu->ResolveCoreVariable("puae_analogmouse_deadzone"), "15");
    EXPECT_EQ(emu->ResolveCoreVariable("puae_analogmouse_speed"), "1.5");
    EXPECT_EQ(emu->ResolveCoreVariable("puae_analogmouse_speed_right"), "1.0");
    r = handler.Handle("set_analog", json{{"x", 1}});
    EXPECT_FALSE(r.contains("note")) << r.dump();
}

namespace {

template <typename F> size_t CountDistinct(const std::vector<PortRegisters>& v, F field)
{
    std::vector<uint16_t> seen;
    for (const auto& r : v)
        if (std::find(seen.begin(), seen.end(), field(r)) == seen.end())
            seen.push_back(field(r));
    return seen.size();
}

size_t CountDiffering(const std::vector<PortRegisters>& a, const std::vector<PortRegisters>& b)
{
    size_t n = 0;
    for (size_t i = 0; i < a.size() && i < b.size(); ++i)
        n += a[i] == b[i] ? 0 : 1;
    return n;
}

// VPOSR / VHPOSR without the light pen latch are only where the beam was when the frame stopped,
// and a replay from a save state (which lands at vpos 0) stops a few cycles from where the live
// frame did. No port device reaches them, so the stick comparison leaves them out.
void DropTheBeam(RecordAndReplay& run)
{
    for (auto* v : {&run.live, &run.replayed, &run.withoutPortInput})
        for (auto& r : *v)
            r.vposr = r.vhposr = 0;
}

// The one frame after a state load whose light pen latch is not the recorded one. Core 1.130.0
// (patch 1670) saves the pen pipeline (the pen as polled, the beam position worked out from it a
// frame later, the latch), which custom_reset cleared on every restore, so the first replayed
// frame latches where history did. The second still latches one colour clock late ($AAAF for
// $AAAE); from the third on every latch matches. Not found: the beam position the second frame
// latches on is worked out at the end of the first from visible_left_border, which libretro's
// horizontal centering (update_video_center_horizontal) recomputes after a load - the likely
// cause, not proven.
constexpr size_t kPenLatchOffFrame = 1;

constexpr size_t kEveryFrame = static_cast<size_t>(-1);

void ExpectSameFrameByFrame(const RecordAndReplay& run, size_t latchSkip = kEveryFrame)
{
    ASSERT_EQ(run.replayed.size(), run.live.size());
    for (size_t i = 0; i < run.live.size(); ++i) {
        PortRegisters replayed = run.replayed[i];
        PortRegisters live = run.live[i];
        if (i == latchSkip) {
            if (!(replayed == live))
                std::printf("frame %zu after the load (latch not compared): live %s, replayed %s\n",
                            i, Describe(live).c_str(), Describe(replayed).c_str());
            replayed.vposr = replayed.vhposr = live.vposr = live.vhposr = 0;
        }
        EXPECT_EQ(Describe(replayed), Describe(live)) << "frame " << i;
    }
}

} // namespace

// The analog joystick and the analog stick mouse, recorded with each frame and replayed: port 1's
// left stick charges POT1DAT, its right stick moves port 0's mouse counters (JOY0DAT), both
// changing every frame. A rewind and replay reads back the same POT0DAT, POT1DAT and JOY0DAT,
// frame by frame; the same replay without the sticks in the recording does not.
TEST(PortDeviceRegisters, RecordedSticksReplayFrameByFrame)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    QuietMachine(*emu, true);
    auto cfg = adm::core::InputConfig::Defaults();
    cfg.portDevices[1] = adm::core::PortDevice::Analog;
    cfg.analogMouse.stick = adm::core::AnalogMouseStick::Right;
    emu->SetInputConfig(cfg);
    for (int i = 0; i < 6; ++i)
        emu->StepOneFrame(false);

    // Both left axes out past the dead zone in the first frame, and the right stick centred in
    // it: the core keeps a pot's last value and the mouse's sub-count remainder in state no save
    // state carries, and these are what set both afresh.
    const double xs[] = {-1.0, -0.6, 0.5, 1.0, 0.8, -0.3, -0.9, 0.35};
    using adm::core::AnalogAxisFromUnit;
    RecordAndReplay run = RunRecordAndReplay(
        *emu, 40,
        [&](int i) {
            emu->SetInjectedAnalogAxis(1, 0, AnalogAxisFromUnit(xs[i % 8]));
            emu->SetInjectedAnalogAxis(1, 1, AnalogAxisFromUnit(xs[(i * 3 + 1) % 8]));
            emu->SetInjectedAnalogAxis(1, 2,
                                       AnalogAxisFromUnit(i == 0      ? 0.0
                                                          : i % 4 < 2 ? 0.9
                                                                      : -0.7));
            emu->SetInjectedAnalogAxis(1, 3,
                                       AnalogAxisFromUnit(i == 0      ? 0.0
                                                          : i % 6 < 3 ? 0.6
                                                                      : -0.2));
        },
        [&]() {
            QuietMachine(*emu);
            Poke(*emu, 0x034, 0x0001); // POTGO: START, every frame, as a paddle reader does
        });

    DropTheBeam(run);
    ExpectSameFrameByFrame(run);
    // The registers moved frame to frame, or the comparison above proves nothing.
    EXPECT_GE(CountDistinct(run.live, [](const PortRegisters& r) { return r.pot1dat; }), 6u);
    EXPECT_GE(CountDistinct(run.live, [](const PortRegisters& r) { return r.joy0dat; }), 10u);
    EXPECT_GT(CountDiffering(run.withoutPortInput, run.live), run.live.size() / 2);
    std::printf("sticks: POT0DAT %04X, POT1DAT %04X..%04X, JOY0DAT %04X..%04X; %zu of %zu frames "
                "differ without them\n",
                run.live.front().pot0dat, run.live.front().pot1dat, run.live.back().pot1dat,
                run.live.front().joy0dat, run.live.back().joy0dat,
                CountDiffering(run.withoutPortInput, run.live), run.live.size());
}

// The light pen and the lightgun, recorded with each frame and replayed: the pen moves across the
// picture and its switch or trigger goes up and down. A rewind and replay reads back the same
// switch (POTGOR bit 12) and trigger (JOY1DAT) frame by frame, and the same latch (VPOSR /
// VHPOSR) on every frame but the second after the load (kPenLatchOffFrame); the same replay without
// the pen in the recording does not.
TEST(PortDeviceRegisters, RecordedPenReplaysFrameByFrame)
{
    for (const auto device : {adm::core::PortDevice::LightPen, adm::core::PortDevice::LightGun}) {
        SCOPED_TRACE(adm::core::PortDeviceName(device));
        auto emu = BootA500();
        if (!emu)
            GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
        QuietMachine(*emu, true);
        SetDevice(*emu, device);
        for (int i = 0; i < 6; ++i)
            emu->StepOneFrame(false);
        const int w = static_cast<int>(emu->GetWidth());
        const int h = static_cast<int>(emu->GetHeight());
        ASSERT_GT(w, 0);

        const RecordAndReplay run = RunRecordAndReplay(
            *emu, 40,
            [&](int i) {
                emu->SetInjectedLightPen(adm::core::PenFromPixel(w / 8 + (i * 37) % (w * 3 / 4),
                                                                 h / 6 + (i * 23) % (h * 2 / 3), w,
                                                                 h),
                                         i % 5 < 2);
            },
            [&]() {
                QuietMachine(*emu);
                Poke(*emu, 0x100, 0x0208); // BPLCON0: LPEN
                Poke(*emu, 0x034, 0x0000); // POTGO: every pot pin an input
            });

        ExpectSameFrameByFrame(run, kPenLatchOffFrame);
        EXPECT_GE(CountDistinct(run.live, [](const PortRegisters& r) { return r.vhposr; }), 20u);
        EXPECT_GT(CountDiffering(run.withoutPortInput, run.live), run.live.size() / 2);
        std::printf("%s: %zu latch positions, %zu of %zu frames differ without the pen\n",
                    adm::core::PortDeviceName(device),
                    CountDistinct(run.live, [](const PortRegisters& r) { return r.vhposr; }),
                    CountDiffering(run.withoutPortInput, run.live), run.live.size());
        if (device == adm::core::PortDevice::LightPen)
            EXPECT_EQ(CountDistinct(run.live, [](const PortRegisters& r) { return r.potgor; }), 2u)
                << "the pen's switch did not show in POTGOR";
        else
            EXPECT_GE(CountDistinct(run.live, [](const PortRegisters& r) { return r.joy1dat; }), 2u)
                << "the gun's trigger did not show in JOY1DAT";
    }
}
