#include "AmigaKeyboardLayout.h"

namespace adm::core {

namespace {

std::vector<AmigaKeyCap> BuildLayout()
{
    std::vector<AmigaKeyCap> k;
    auto add = [&k](const char* label, const char* name, int code, float x, float y, float w = 1,
                    float h = 1, bool modifier = false) {
        k.push_back({label, name, code, x, y, w, h, modifier});
    };
    constexpr float r0 = 0, r1 = 1.25f, r2 = 2.25f, r3 = 3.25f, r4 = 4.25f, r5 = 5.25f;

    // Function row.
    add("Esc", "Escape", 27, 0, r0, 1.25f);
    static const char* const kF[] = {"F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10"};
    for (int i = 0; i < 10; ++i)
        add(kF[i], kF[i], 282 + i, 1.75f + i * 1.25f + (i >= 5 ? 0.25f : 0.0f), r0, 1.25f);

    // Number row.
    add("`", "Backquote", 96, 0, r1);
    static const char* const kDigits[] = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"};
    static const int kDigitCodes[] = {49, 50, 51, 52, 53, 54, 55, 56, 57, 48};
    for (int i = 0; i < 10; ++i)
        add(kDigits[i], kDigits[i], kDigitCodes[i], 1.0f + i, r1);
    add("-", "Minus", 45, 11, r1);
    add("=", "Equals", 61, 12, r1);
    add("\\", "Backslash", 92, 13, r1);
    add("BS", "Backspace", 8, 14, r1);

    // QWERTY row.
    add("Tab", "Tab", 9, 0, r2, 1.5f);
    static const char* const kTop[] = {"Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P"};
    static const int kTopCodes[] = {113, 119, 101, 114, 116, 121, 117, 105, 111, 112};
    for (int i = 0; i < 10; ++i)
        add(kTop[i], kTop[i], kTopCodes[i], 1.5f + i, r2);
    add("[", "Left Bracket", 91, 11.5f, r2);
    add("]", "Right Bracket", 93, 12.5f, r2);
    add("Return", "Return", 13, 13.5f, r2, 1.5f, 2.0f);

    // Home row.
    add("Ctrl", "Ctrl", 306, 0, r3, 1.0f, 1.0f, true);
    add("Caps", "Caps Lock", 301, 1.0f, r3, 1.25f);
    static const char* const kHome[] = {"A", "S", "D", "F", "G", "H", "J", "K", "L"};
    static const int kHomeCodes[] = {97, 115, 100, 102, 103, 104, 106, 107, 108};
    for (int i = 0; i < 9; ++i)
        add(kHome[i], kHome[i], kHomeCodes[i], 2.25f + i, r3);
    add(";", "Semicolon", 59, 11.25f, r3);
    add("'", "Quote", 39, 12.25f, r3);

    // Bottom letter row.
    add("Shift", "Left Shift", 304, 0, r4, 2.25f, 1.0f, true);
    static const char* const kBottom[] = {"Z", "X", "C", "V", "B", "N", "M"};
    static const int kBottomCodes[] = {122, 120, 99, 118, 98, 110, 109};
    for (int i = 0; i < 7; ++i)
        add(kBottom[i], kBottom[i], kBottomCodes[i], 2.25f + i, r4);
    add(",", "Comma", 44, 9.25f, r4);
    add(".", "Period", 46, 10.25f, r4);
    add("/", "Slash", 47, 11.25f, r4);
    add("Shift", "Right Shift", 303, 12.25f, r4, 2.75f, 1.0f, true);

    // Space bar row.
    add("Alt", "Left Alt", 308, 1.0f, r5, 1.25f, 1.0f, true);
    add("A", "Left Amiga", 311, 2.25f, r5, 1.25f, 1.0f, true);
    add("Space", "Space", 32, 3.5f, r5, 8.0f);
    add("A", "Right Amiga", 312, 11.5f, r5, 1.25f, 1.0f, true);
    add("Alt", "Right Alt", 307, 12.75f, r5, 1.25f, 1.0f, true);

    // Del, Help and the cursor keys.
    add("Del", "Delete", 127, 15.5f, r1, 1.5f);
    add("Help", "Help", 315, 17.0f, r1, 1.5f);
    add("Up", "Cursor Up", 273, 16.5f, r3);
    add("Left", "Cursor Left", 276, 15.5f, r4);
    add("Down", "Cursor Down", 274, 16.5f, r4);
    add("Right", "Cursor Right", 275, 17.5f, r4);

    // Numeric keypad. The Amiga's ( and ) come from Home and End in PuAE's table.
    add("(", "Keypad (", 278, 19, r1);
    add(")", "Keypad )", 279, 20, r1);
    add("/", "Keypad /", 267, 21, r1);
    add("*", "Keypad *", 268, 22, r1);
    add("7", "Keypad 7", 263, 19, r2);
    add("8", "Keypad 8", 264, 20, r2);
    add("9", "Keypad 9", 265, 21, r2);
    add("-", "Keypad -", 269, 22, r2);
    add("4", "Keypad 4", 260, 19, r3);
    add("5", "Keypad 5", 261, 20, r3);
    add("6", "Keypad 6", 262, 21, r3);
    add("+", "Keypad +", 270, 22, r3);
    add("1", "Keypad 1", 257, 19, r4);
    add("2", "Keypad 2", 258, 20, r4);
    add("3", "Keypad 3", 259, 21, r4);
    add("Enter", "Keypad Enter", 271, 22, r4, 1.0f, 2.0f);
    add("0", "Keypad 0", 256, 19, r5, 2.0f);
    add(".", "Keypad .", 266, 21, r5);
    return k;
}

} // namespace

const std::vector<AmigaKeyCap>& AmigaKeyboardLayout()
{
    static const std::vector<AmigaKeyCap> kLayout = BuildLayout();
    return kLayout;
}

const AmigaKeyCap* FindAmigaKeyCap(int code)
{
    for (const auto& cap : AmigaKeyboardLayout())
        if (cap.code == code)
            return &cap;
    return nullptr;
}

} // namespace adm::core
