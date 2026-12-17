#include "core/AmigaEmulator.h"
#include "core/InputConfig.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>

// Input configuration on a real machine: the keyboard joystick routed to either Amiga port,
// autofire from the frame counter, and the mouse port handed back to the mouse when nothing is
// routed there any more. The keyboard joystick is driven through SetKeyboardJoyButton, as the
// view does from the configured keys; PollGamepad runs in the core's own input poll.
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "puae_libretro.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "puae_libretro.dylib";
#else
constexpr const char* kCoreName = "puae_libretro.so";
#endif

constexpr uint32_t kJoy0Dat = 0x00A;
constexpr uint32_t kJoy1Dat = 0x00C;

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

void Route(adm::AmigaEmulator& emu, int amigaPort,
           adm::core::Autofire autofire = adm::core::Autofire::Off)
{
    auto cfg = adm::core::InputConfig::Defaults();
    cfg.keyboardJoystick.routing.amigaPort = amigaPort;
    cfg.keyboardJoystick.routing.autofire = autofire;
    cfg.keyboardJoystick.routing.autofireFrames = 2;
    emu.SetInputConfig(cfg);
}

} // namespace

TEST(InputRouting, TheKeyboardJoystickDrivesThePortItIsRoutedTo)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    emu->SetKeyboardJoystickEnabled(true);

    // Down on a joystick reads as JOYxDAT = $0001 (X1 xor X0 = 1, the rest 0).
    Route(*emu, 1);
    emu->SetKeyboardJoyButton(adm::core::joypad::Down, true);
    for (int i = 0; i < 3; ++i)
        emu->StepOneFrame(false);
    EXPECT_EQ(Reg(*emu, kJoy1Dat), 0x0001);
    EXPECT_EQ(emu->GetHostJoypadMask(1), 1u << adm::core::joypad::Down);
    EXPECT_EQ(emu->GetHostJoypadMask(0), 0u);
    EXPECT_FALSE(emu->IsJoypadPortActive(1)) << "port 1 routing must not touch the mouse port";

    emu->SetKeyboardJoyButton(adm::core::joypad::Down, false);
    for (int i = 0; i < 3; ++i)
        emu->StepOneFrame(false);
    EXPECT_EQ(Reg(*emu, kJoy1Dat), 0x0000);

    // The same stick in the mouse port.
    Route(*emu, 0);
    emu->SetKeyboardJoyButton(adm::core::joypad::Down, true);
    for (int i = 0; i < 3; ++i)
        emu->StepOneFrame(false);
    EXPECT_TRUE(emu->IsJoypadPortActive(1)) << "using a stick routed to port 0 plugs it in";
    EXPECT_EQ(Reg(*emu, kJoy0Dat), 0x0001);
    EXPECT_EQ(Reg(*emu, kJoy1Dat), 0x0000);
    EXPECT_EQ(emu->GetHostJoypadMask(0), 1u << adm::core::joypad::Down);

    // Disconnected: nothing reaches either port.
    Route(*emu, -1);
    for (int i = 0; i < 3; ++i)
        emu->StepOneFrame(false);
    EXPECT_EQ(emu->GetHostJoypadMask(0) | emu->GetHostJoypadMask(1), 0u);
    EXPECT_EQ(Reg(*emu, kJoy1Dat), 0x0000);
}

TEST(InputRouting, AutofireTogglesFireFromTheFrameCounter)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    emu->SetKeyboardJoystickEnabled(true);
    Route(*emu, 1, adm::core::Autofire::Fire1);
    emu->SetKeyboardJoyButton(adm::core::joypad::B, true);

    std::string pattern;
    for (int i = 0; i < 16; ++i) {
        emu->StepOneFrame(false);
        pattern += (emu->GetHostJoypadMask(1) & (1u << adm::core::joypad::B)) ? '1' : '0';
    }
    // Two frames down, two up - wherever in the cycle the run started.
    EXPECT_NE(pattern.find("11001100"), std::string::npos) << pattern;
    EXPECT_EQ(pattern.find("111"), std::string::npos) << pattern;
    EXPECT_EQ(pattern.find("000"), std::string::npos) << pattern;
}

TEST(InputRouting, RoutingAwayFromTheMousePortGivesItBackToTheMouse)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/";
    emu->SetKeyboardJoystickEnabled(true);

    Route(*emu, 0);
    emu->SetKeyboardJoyButton(adm::core::joypad::Down, true);
    for (int i = 0; i < 3; ++i)
        emu->StepOneFrame(false);
    ASSERT_TRUE(emu->IsJoypadPortActive(1));
    emu->SetKeyboardJoyButton(adm::core::joypad::Down, false);

    Route(*emu, 1);
    EXPECT_FALSE(emu->IsJoypadPortActive(1));
    for (int i = 0; i < 3; ++i)
        emu->StepOneFrame(false);

    // The mouse counters in JOY0DAT move again with mouse motion.
    const uint16_t before = Reg(*emu, kJoy0Dat);
    for (int i = 0; i < 5; ++i) {
        emu->SetMouseState(6, 0, false, false, false);
        emu->StepOneFrame(false);
    }
    emu->SetMouseState(0, 0, false, false, false);
    const uint16_t after = Reg(*emu, kJoy0Dat);
    EXPECT_NE(after & 0x00FF, before & 0x00FF)
        << "JOY0DAT's horizontal counter did not move: the mouse did not come back";
}
