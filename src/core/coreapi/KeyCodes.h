#pragma once

// KeyCodes.h - the host's input codes (libretro's RetroKey and RetroPad ids, which the host keeps
// internally and saves in frame history and recordings) against the core API's (Amiga raw
// keycodes, PKC_JOY_* bits). core-api.md, "Key codes" and F15/F16.
//
// RetroKey -> Amiga is PuAE's own keyboard_translation table (libretro-mapper.h), so a key reaches
// the Amiga as the same key it did on PuAE. Several RetroKeys share an Amiga key (Right Amiga is
// RCTRL, PAGEDOWN, RMETA and RSUPER).

#include <cstdint>

namespace adm::pkc {

// RetroKey ids run 0 .. kRetroKeyLast - 1.
constexpr unsigned kRetroKeyLast = 324;

// The Amiga raw keycode (0x00-0x7F) of a RetroKey, or PKC_KEY_NONE (0xFF) when it has none.
uint32_t AmigaKeyFromRetroKey(unsigned retroKey);

// RetroPad buttons held (bit n = id n, 16 ids) as PKC_JOY_* bits. SELECT, L2, R2, L3 and R3
// have no PKC_JOY_ bit (F16).
uint32_t JoyFromRetroPad(uint32_t retroPadBits);

} // namespace adm::pkc
