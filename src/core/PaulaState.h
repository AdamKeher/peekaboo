#pragma once

#include <cstdint>

#include "PaulaStateSnapshot.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

/**
 * @brief Paula's four channels as get_paula_state reports them, read from the machine.
 *
 * `hostMuted` is whether the host has the sound off; `channelMask` the channels the user lets
 * through (the Audio Channels window's mute/solo). A held silence (--silent) overrides both, as
 * it overrides what is heard. The per-frame scope figures (sample count, peak, RMS) are left at
 * zero: they belong to whoever draws the scopes.
 */
PaulaStateSnapshot BuildPaulaState(AmigaEmulator& emu, bool hostMuted, uint8_t channelMask);

} // namespace adm::core
