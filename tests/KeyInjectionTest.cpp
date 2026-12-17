#include "core/AmigaEmulator.h"

#include <gtest/gtest.h>

#include <memory>

// Injected key presses (press_key, type_text, the keyboard reset). The core turns one frame's
// key events into Amiga key codes in RetroKey order, and every modifier's code is above every
// character's, so a modifier pressed on the same frame as its key reaches the Amiga after it:
// Shift+A typed "a", RAmiga+V typed "v". A modifier has to go down a frame earlier.
namespace {

using adm::AmigaEmulator;
using RetroKey = AmigaEmulator::RetroKey;

constexpr int kKeyA = 97;  // RETROK_a
constexpr int kKeyV = 118; // RETROK_v

// No core is loaded, so a press at a future frame stays queued where it can be read back.
std::unique_ptr<AmigaEmulator> Emulator()
{
    return std::make_unique<AmigaEmulator>(); // ~5 MB: not on the stack
}

} // namespace

TEST(KeyInjection, AModifierGoesDownAFrameBeforeItsKeyAndUpWithIt)
{
    auto emu = Emulator();
    const int rAmiga = static_cast<int>(RetroKey::RSuper);
    const auto press = emu->PressKeyAt(kKeyV, 10, 3, {rAmiga});

    EXPECT_EQ(press.pressFrame, 11u); // the key's own frame
    EXPECT_EQ(press.releaseFrame, 14u);
    const auto pending = emu->GetPendingKeys();
    ASSERT_EQ(pending.size(), 2u);
    EXPECT_EQ(pending[0].code, rAmiga);
    EXPECT_EQ(pending[0].pressFrame, 10u);
    EXPECT_EQ(pending[0].durationFrames, 4u); // up on frame 14, with the key
    EXPECT_EQ(pending[1].code, kKeyV);
    EXPECT_EQ(pending[1].pressFrame, 11u);
    EXPECT_EQ(pending[1].durationFrames, 3u);
}

TEST(KeyInjection, AKeyWithNoModifierKeepsItsFrame)
{
    auto emu = Emulator();
    const auto press = emu->PressKeyAt(kKeyA, 10, 1);

    EXPECT_EQ(press.pressFrame, 10u);
    EXPECT_EQ(press.releaseFrame, 11u);
    const auto pending = emu->GetPendingKeys();
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].pressFrame, 10u);
    EXPECT_EQ(pending[0].durationFrames, 1u);
}

TEST(KeyInjection, ASecondShiftedPressWaitsForTheFirstShiftToComeUp)
{
    auto emu = Emulator();
    const std::vector<int> shift{static_cast<int>(RetroKey::LShift)};
    const auto first = emu->PressKeyAt(kKeyA, 10, 1, shift);
    const auto second = emu->PressKeyAt(kKeyA, 10, 1, shift);

    EXPECT_EQ(first.pressFrame, 11u);
    EXPECT_EQ(first.releaseFrame, 12u);
    EXPECT_TRUE(second.queued);
    // Shift is free from frame 12; one frame up between the presses, then Shift, then A.
    EXPECT_EQ(second.pressFrame, 14u);
    EXPECT_EQ(second.releaseFrame, 15u);
}
