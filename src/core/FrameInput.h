#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace adm::core {

// Host input resolved for one emulated frame, captured alongside the machine state so a
// recorded frame can be re-executed and land on the same result. Without it a replayed
// frame drifts the moment anything is driving the machine.
//
// This is the input as the core sees it after polling - joypad buttons already merged
// with injected ones, mouse deltas as they will be consumed - not the raw host events.
struct FrameInput
{
    struct KeyEvent
    {
        uint16_t key = 0; // AmigaEmulator::RetroKey
        bool down = false;

        bool operator==(const KeyEvent&) const = default;
    };

    // A light pen or lightgun (Amiga port 1): where it points, as core::PenPoint has it -
    // fractions of the picture's width and height - and whether its trigger is held.
    struct Pen
    {
        double u = 0.5;
        double v = 0.5;
        bool inside = true;
        bool trigger = false;

        bool operator==(const Pen&) const = default;
    };

    static constexpr int kAnalogPorts = 2;
    static constexpr int kAnalogAxes = 4;

    uint16_t joypad[2] = {}; // libretro joypad button bitmask, one per port
    int16_t mouseDeltaX = 0;
    int16_t mouseDeltaY = 0;
    uint8_t mouseButtons = 0;        // bit 0 left, bit 1 right, bit 2 middle
    std::vector<uint16_t> keysDown;  // keys held at the start of the frame
    std::vector<KeyEvent> keyEvents; // key edges delivered during the frame, in order
    // Both analog sticks of each Amiga port, as AmigaEmulator::GetAnalogAxis answers them
    // (injected axes merged): [port][0] left x, [1] left y, [2] right x, [3] right y, in
    // libretro's -32767..32767. The core reads every one of them each frame, for the analog
    // joystick and the analog stick mouse, whatever is plugged in.
    int16_t analog[kAnalogPorts][kAnalogAxes] = {};
    // The light pen or lightgun, while one is plugged in; empty otherwise.
    std::optional<Pen> pen;

    bool operator==(const FrameInput&) const = default;
};

} // namespace adm::core
