// The host's RetroKey / RetroPad codes against the core API's Amiga keycodes and PKC_JOY_ bits
// (src/core/coreapi/KeyCodes.h; core-api.md "Key codes", F15/F16).

#include "core/coreapi/KeyCodes.h"
#include "core/coreapi/peekaboo_core.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <set>

using namespace adm::pkc;

namespace {

// libretro.h's RetroKey ids used below.
enum : unsigned {
    kBackspace = 8,
    kReturn = 13,
    kPause = 19,
    kEscape = 27,
    kSpace = 32,
    kRightParen = 41,
    kPlus = 43,
    kMinus = 45,
    k0 = 48,
    k1 = 49,
    kLess = 60,
    kEquals = 61,
    kGreater = 62,
    kBackquote = 96,
    kA = 97,
    kZ = 122,
    kDelete = 127,
    kKp0 = 256,
    kKpEnter = 271,
    kUp = 273,
    kDown = 274,
    kRight = 275,
    kLeft = 276,
    kInsert = 277,
    kHome = 278,
    kEnd = 279,
    kPageUp = 280,
    kPageDown = 281,
    kF1 = 282,
    kF10 = 291,
    kF11 = 292,
    kF12 = 293,
    kCapsLock = 301,
    kScrollLock = 302,
    kRShift = 303,
    kLShift = 304,
    kRCtrl = 305,
    kLCtrl = 306,
    kRAlt = 307,
    kLAlt = 308,
    kRMeta = 309,
    kLMeta = 310,
    kLSuper = 311,
    kRSuper = 312,
    kHelp = 315,
    kPrint = 316,
    kOem102 = 323,
};

} // namespace

TEST(CoreApiKeyCodes, KnownKeys)
{
    EXPECT_EQ(AmigaKeyFromRetroKey(kBackquote), 0x00u);
    EXPECT_EQ(AmigaKeyFromRetroKey(k1), 0x01u);
    EXPECT_EQ(AmigaKeyFromRetroKey(k0), 0x0Au);
    EXPECT_EQ(AmigaKeyFromRetroKey(kA), 0x20u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kZ), 0x31u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kSpace), 0x40u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kBackspace), 0x41u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kReturn), 0x44u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kEscape), 0x45u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kDelete), 0x46u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kKp0), 0x0Fu);
    EXPECT_EQ(AmigaKeyFromRetroKey(kKpEnter), 0x43u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kUp), 0x4Cu);
    EXPECT_EQ(AmigaKeyFromRetroKey(kDown), 0x4Du);
    EXPECT_EQ(AmigaKeyFromRetroKey(kRight), 0x4Eu);
    EXPECT_EQ(AmigaKeyFromRetroKey(kLeft), 0x4Fu);
    EXPECT_EQ(AmigaKeyFromRetroKey(kHome), 0x5Au);
    EXPECT_EQ(AmigaKeyFromRetroKey(kEnd), 0x5Bu);
    EXPECT_EQ(AmigaKeyFromRetroKey(kF1), 0x50u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kF10), 0x59u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kLShift), 0x60u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kRShift), 0x61u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kCapsLock), 0x62u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kLCtrl), 0x63u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kLAlt), 0x64u);
    EXPECT_EQ(AmigaKeyFromRetroKey(kRAlt), 0x65u);
}

// F15: keys PuAE's hotkeys use that have no Amiga key.
TEST(CoreApiKeyCodes, KeysWithoutAnAmigaKey)
{
    for (unsigned k : std::initializer_list<unsigned>{0, kPause, kF11, kF12, kScrollLock, kPrint})
        EXPECT_EQ(AmigaKeyFromRetroKey(k), uint32_t(PKC_KEY_NONE)) << k;
    EXPECT_EQ(AmigaKeyFromRetroKey(kRetroKeyLast), uint32_t(PKC_KEY_NONE));
    EXPECT_EQ(AmigaKeyFromRetroKey(100000), uint32_t(PKC_KEY_NONE));
}

// Keys that share an Amiga key all make that key.
TEST(CoreApiKeyCodes, SharedKeysMakeTheSameAmigaKey)
{
    const struct
    {
        uint32_t amiga;
        std::set<unsigned> keys;
    } groups[] = {
        {0x67, {kRCtrl, kPageDown, kRMeta, kRSuper}}, // Right Amiga
        {0x66, {kPageUp, kLMeta, kLSuper}},           // Left Amiga
        {0x5F, {kInsert, kHelp}},                     // Help
        {0x0B, {kRightParen, kMinus}},                // -
        {0x0C, {kPlus, kEquals, 161, 223}},           // =
        {0x30, {kLess, kGreater, kOem102}},           // <>
        {0x0D, {92, 160, 180}},                       // backslash
        {0x1A, {91, 162, 252}},                       // [
        {0x28, {108, 163, 228}},                      // l
        {0x27, {107, 164, 246}},                      // k
    };
    for (const auto& g : groups) {
        std::set<unsigned> found;
        for (unsigned k = 0; k < kRetroKeyLast; ++k)
            if (AmigaKeyFromRetroKey(k) == g.amiga)
                found.insert(k);
        EXPECT_EQ(found, g.keys) << "Amiga key " << g.amiga;
    }
}

// Every key there is: each RetroKey with an Amiga key makes a raw keycode, and how many of each.
TEST(CoreApiKeyCodes, EveryKeyMakesAnAmigaKey)
{
    int mapped = 0;
    std::set<uint32_t> codes;
    for (unsigned k = 0; k < kRetroKeyLast; ++k) {
        const uint32_t amiga = AmigaKeyFromRetroKey(k);
        if (amiga == PKC_KEY_NONE)
            continue;
        ++mapped;
        codes.insert(amiga);
        ASSERT_LT(amiga, 0x80u) << k;
    }
    // PuAE's table (core 1.139.0): 116 RetroKeys, 96 Amiga keys.
    EXPECT_EQ(mapped, 116);
    EXPECT_EQ(codes.size(), 96u);
}

// F16: the eleven buttons with a PKC_JOY_ bit, each its own; SELECT, L2, R2, L3 and R3 have none.
TEST(CoreApiKeyCodes, PadButtons)
{
    EXPECT_EQ(JoyFromRetroPad(1u << 0), uint32_t(PKC_JOY_FIRE1));    // B
    EXPECT_EQ(JoyFromRetroPad(1u << 8), uint32_t(PKC_JOY_FIRE2));    // A
    EXPECT_EQ(JoyFromRetroPad(1u << 9), uint32_t(PKC_JOY_FIRE3));    // X
    EXPECT_EQ(JoyFromRetroPad(1u << 1), uint32_t(PKC_JOY_YELLOW));   // Y
    EXPECT_EQ(JoyFromRetroPad(1u << 3), uint32_t(PKC_JOY_PLAY));     // START
    EXPECT_EQ(JoyFromRetroPad(1u << 10), uint32_t(PKC_JOY_REWIND));  // L
    EXPECT_EQ(JoyFromRetroPad(1u << 11), uint32_t(PKC_JOY_FORWARD)); // R
    EXPECT_EQ(JoyFromRetroPad(1u << 4), uint32_t(PKC_JOY_UP));
    EXPECT_EQ(JoyFromRetroPad(1u << 5), uint32_t(PKC_JOY_DOWN));
    EXPECT_EQ(JoyFromRetroPad(1u << 6), uint32_t(PKC_JOY_LEFT));
    EXPECT_EQ(JoyFromRetroPad(1u << 7), uint32_t(PKC_JOY_RIGHT));

    const uint32_t noBit = (1u << 2) | (1u << 12) | (1u << 13) | (1u << 14) | (1u << 15);
    EXPECT_EQ(JoyFromRetroPad(noBit), 0u);
    // Buttons held together are their bits together.
    for (uint32_t bits = 0; bits < 0x10000; ++bits) {
        uint32_t each = 0;
        for (int id = 0; id < 16; ++id)
            if (bits & (1u << id))
                each |= JoyFromRetroPad(1u << id);
        ASSERT_EQ(JoyFromRetroPad(bits), each) << bits;
    }
}
