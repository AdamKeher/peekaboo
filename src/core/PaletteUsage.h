#pragma once

#include <cstdint>

#include "AmigaCustom.h"

namespace adm::core {

// The OCS/ECS colour table: COLOR00-COLOR31. An AGA machine has 256 registers, reached through
// BPLCON3's bank select, but these 32 are the ones every chipset shares.
inline constexpr int kPaletteRegisterCount = 32;

// MachineConfig::chipsetMask's AGA bit (the core's CSMASK_AGA).
inline constexpr int kChipsetMaskAga = 4;

/**
 * @brief Which colour registers the current screen mode can put on screen.
 *
 * Decoded from the last-written BPLCON0/2/3/4 and SPRxCTL and the live DMACONR - the same write
 * shadow the rest of the Display window reads, so a Copper split to another mode lower down the
 * screen is described as the mode that was set last.
 *
 * A register is reachable by the bitplanes when some bitplane pixel value selects it in this
 * mode (COLOR00 always: it is the background and the border), and by the sprites when sprite
 * DMA is on and some sprite pixel value selects it (COLOR17-19 for sprites 0/1 and so on;
 * COLOR16, 20, 24 and 28 only through an attached pair).
 */
struct PaletteUsage
{
    uint32_t bitplanes = 0; // bit n set: a bitplane pixel can select COLORn
    uint32_t sprites = 0;   // bit n set: a sprite pixel can select COLORn

    // The most distinct colours this mode can show from a palette that does not change during
    // the frame: every reachable pen (all 256 on AGA, not only the 32 above), the Extra
    // Half-Brite halves, the HAM colour space. A frame with more colours than this had its
    // palette rewritten while it was being drawn - once the black of the blanking around the
    // picture (and of an ECS blanked border) is allowed for: see ReachablePenIsBlack.
    int staticColours = 0;

    int planes = 0; // BPU as Denise reads it on this chipset
    bool ham = false;
    bool extraHalfBrite = false;
    bool dualPlayfield = false;
    bool bitplaneDma = false;
    bool spriteDma = false;

    bool ByBitplanes(int n) const { return n >= 0 && n < 32 && ((bitplanes >> n) & 1u) != 0; }
    bool BySprites(int n) const { return n >= 0 && n < 32 && ((sprites >> n) & 1u) != 0; }
};

// `chipsetMask` is MachineConfig::chipsetMask. AGA gives BPLCON0's fourth BPU bit, BPLCON2's
// KILLEHB, BPLCON3's PF2OF and BPLCON4's BPLAM/ESPRM/OSPRM their meaning; without it they are
// ignored, as OCS/ECS Denise ignores them.
PaletteUsage DescribePaletteUsage(const Custom& regs, int chipsetMask);

// Whether one of the 32 registers `usage` reaches holds black as last written, or halves to it
// under Extra Half-Brite. A frame always has black outside the picture (the blanking), so black
// in a frame counts against the limit only when the palette has it too; otherwise it is one
// colour more than the pens.
bool ReachablePenIsBlack(const PaletteUsage& usage, const Custom& regs);

} // namespace adm::core
