// KeyCodes.cpp - see KeyCodes.h.

#include "KeyCodes.h"

#include "peekaboo_core.h"

#include <array>
#include <utility>

namespace adm::pkc {
namespace {

// PuAE's keyboard_translation (libretro-mapper.h, core 1.139.0), every RetroKey that has an Amiga
// key: {RetroKey, Amiga raw keycode}. Generated from the PuAE source; RetroKeys not listed have
// none.
constexpr std::pair<unsigned, uint8_t> kRetroToAmiga[] = {
    {8, 0x41},   // BACKSPACE
    {9, 0x42},   // TAB
    {13, 0x44},  // RETURN
    {27, 0x45},  // ESCAPE
    {32, 0x40},  // SPACE
    {35, 0x2B},  // HASH
    {39, 0x2A},  // QUOTE
    {41, 0x0B},  // RIGHTPAREN
    {43, 0x0C},  // PLUS
    {44, 0x38},  // COMMA
    {45, 0x0B},  // MINUS
    {46, 0x39},  // PERIOD
    {47, 0x3A},  // SLASH
    {48, 0x0A},  // 0
    {49, 0x01},  // 1
    {50, 0x02},  // 2
    {51, 0x03},  // 3
    {52, 0x04},  // 4
    {53, 0x05},  // 5
    {54, 0x06},  // 6
    {55, 0x07},  // 7
    {56, 0x08},  // 8
    {57, 0x09},  // 9
    {59, 0x29},  // SEMICOLON
    {60, 0x30},  // LESS
    {61, 0x0C},  // EQUALS
    {62, 0x30},  // GREATER
    {91, 0x1A},  // LEFTBRACKET
    {92, 0x0D},  // BACKSLASH
    {93, 0x1B},  // RIGHTBRACKET
    {96, 0x00},  // BACKQUOTE
    {97, 0x20},  // a
    {98, 0x35},  // b
    {99, 0x33},  // c
    {100, 0x22}, // d
    {101, 0x12}, // e
    {102, 0x23}, // f
    {103, 0x24}, // g
    {104, 0x25}, // h
    {105, 0x17}, // i
    {106, 0x26}, // j
    {107, 0x27}, // k
    {108, 0x28}, // l
    {109, 0x37}, // m
    {110, 0x36}, // n
    {111, 0x18}, // o
    {112, 0x19}, // p
    {113, 0x10}, // q
    {114, 0x13}, // r
    {115, 0x21}, // s
    {116, 0x14}, // t
    {117, 0x16}, // u
    {118, 0x34}, // v
    {119, 0x11}, // w
    {120, 0x32}, // x
    {121, 0x15}, // y
    {122, 0x31}, // z
    {127, 0x46}, // DELETE
    {160, 0x0D}, // WORLD_0
    {161, 0x0C}, // WORLD_1
    {162, 0x1A}, // WORLD_2
    {163, 0x28}, // WORLD_3
    {164, 0x27}, // WORLD_4
    {180, 0x0D}, // Latin-1 acute accent
    {223, 0x0C}, // Latin-1 sharp s
    {228, 0x28}, // Latin-1 a umlaut
    {246, 0x27}, // Latin-1 o umlaut
    {252, 0x1A}, // Latin-1 u umlaut
    {256, 0x0F}, // KP0
    {257, 0x1D}, // KP1
    {258, 0x1E}, // KP2
    {259, 0x1F}, // KP3
    {260, 0x2D}, // KP4
    {261, 0x2E}, // KP5
    {262, 0x2F}, // KP6
    {263, 0x3D}, // KP7
    {264, 0x3E}, // KP8
    {265, 0x3F}, // KP9
    {266, 0x3C}, // KP_PERIOD
    {267, 0x5C}, // KP_DIVIDE
    {268, 0x5D}, // KP_MULTIPLY
    {269, 0x4A}, // KP_MINUS
    {270, 0x5E}, // KP_PLUS
    {271, 0x43}, // KP_ENTER
    {273, 0x4C}, // UP
    {274, 0x4D}, // DOWN
    {275, 0x4E}, // RIGHT
    {276, 0x4F}, // LEFT
    {277, 0x5F}, // INSERT
    {278, 0x5A}, // HOME
    {279, 0x5B}, // END
    {280, 0x66}, // PAGEUP
    {281, 0x67}, // PAGEDOWN
    {282, 0x50}, // F1
    {283, 0x51}, // F2
    {284, 0x52}, // F3
    {285, 0x53}, // F4
    {286, 0x54}, // F5
    {287, 0x55}, // F6
    {288, 0x56}, // F7
    {289, 0x57}, // F8
    {290, 0x58}, // F9
    {291, 0x59}, // F10
    {301, 0x62}, // CAPSLOCK
    {303, 0x61}, // RSHIFT
    {304, 0x60}, // LSHIFT
    {305, 0x67}, // RCTRL
    {306, 0x63}, // LCTRL
    {307, 0x65}, // RALT
    {308, 0x64}, // LALT
    {309, 0x67}, // RMETA
    {310, 0x66}, // LMETA
    {311, 0x66}, // LSUPER
    {312, 0x67}, // RSUPER
    {315, 0x5F}, // HELP
    {323, 0x30}, // OEM_102
};

struct Tables
{
    std::array<uint8_t, kRetroKeyLast> toAmiga{};
};

const Tables& Get()
{
    static const Tables tables = [] {
        Tables t;
        t.toAmiga.fill(PKC_KEY_NONE);
        for (const auto& [retro, amiga] : kRetroToAmiga)
            t.toAmiga[retro] = amiga;
        return t;
    }();
    return tables;
}

// RetroPad ids (libretro.h) and the PKC_JOY_ bit each carries.
constexpr std::pair<unsigned, uint32_t> kPad[] = {
    {0, PKC_JOY_FIRE1},    // B
    {1, PKC_JOY_YELLOW},   // Y
    {3, PKC_JOY_PLAY},     // START
    {4, PKC_JOY_UP},       // UP
    {5, PKC_JOY_DOWN},     // DOWN
    {6, PKC_JOY_LEFT},     // LEFT
    {7, PKC_JOY_RIGHT},    // RIGHT
    {8, PKC_JOY_FIRE2},    // A
    {9, PKC_JOY_FIRE3},    // X
    {10, PKC_JOY_REWIND},  // L
    {11, PKC_JOY_FORWARD}, // R
};

} // namespace

uint32_t AmigaKeyFromRetroKey(unsigned retroKey)
{
    return retroKey < kRetroKeyLast ? Get().toAmiga[retroKey] : uint32_t(PKC_KEY_NONE);
}

uint32_t JoyFromRetroPad(uint32_t retroPadBits)
{
    uint32_t joy = 0;
    for (const auto& [id, bit] : kPad)
        if (retroPadBits & (1u << id))
            joy |= bit;
    return joy;
}

} // namespace adm::pkc
