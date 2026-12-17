#pragma once

#include <vector>

// The Amiga keyboard as a table of key caps: an A500's US layout, positioned in key units
// (one ordinary key is 1 x 1), with the RetroKey code the host sends for each so PuAE's own
// translation (libretro-mapper.h keyboard_translation) produces that Amiga key. The on-screen
// keyboard draws it; the key-remap picker lists it.

namespace adm::core {

struct AmigaKeyCap
{
    const char* label; // what is printed on the cap: "Esc", "F1", "Help", "A"
    const char* name;  // what a list calls it: "Escape", "Help", "Left Amiga", "Keypad 7"
    int code;          // RetroKey code
    float x, y;        // top-left, in key units
    float w, h;        // size, in key units
    bool modifier;     // Shift, Ctrl, Alt, Amiga: held while another key is pressed
};

const std::vector<AmigaKeyCap>& AmigaKeyboardLayout();
// The whole layout's size, in key units.
constexpr float kAmigaKeyboardWidth = 23.0f;
constexpr float kAmigaKeyboardHeight = 6.25f;
// The cap for a RetroKey code, or nullptr. Where two codes reach the same Amiga key, the
// layout holds the one listed there.
const AmigaKeyCap* FindAmigaKeyCap(int code);

} // namespace adm::core
