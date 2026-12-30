#pragma once

#include <cstdint>

#include "PaulaStateSnapshot.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

struct Custom;

/**
 * @brief Paula's four channels as get_paula_state reports them, read from the machine.
 *
 * `hostMuted` is whether the host has the sound off; `channelMask` the channels the user lets
 * through (the Audio Channels window's mute/solo). A held silence (--silent) overrides both, as
 * it overrides what is heard. The per-frame scope figures (sample count, peak, RMS) are left at
 * zero: they belong to whoever draws the scopes.
 */
PaulaStateSnapshot BuildPaulaState(AmigaEmulator& emu, bool hostMuted, uint8_t channelMask);

/**
 * @brief The register half of BuildPaulaState: the four channels from a register snapshot.
 *
 * INTREQ, INTENA and ADKCON are SET/CLR registers whose snapshot word is the last one written,
 * so the interrupt and modulation flags come from INTREQR, INTENAR and ADKCONR, as DMA comes from
 * DMACONR. `available` and the host's fields are left for the caller.
 */
PaulaStateSnapshot PaulaStateFromCustom(const Custom& regs, uint8_t channelMask);

} // namespace adm::core
