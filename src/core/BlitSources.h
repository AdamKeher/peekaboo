#pragma once

#include <cstdint>
#include <vector>

#include "AmigaEmulator.h"
#include "BlitProfiler.h"

namespace adm::core {

// What each blit moved through its channels, taken from the frame's DMA record.
//
// With a cycle-exact blitter the record carries every blitter slot: the register (BLTADAT $74,
// BLTBDAT $72, BLTCDAT $70 for the source reads, $00 for a D write), the chip address and the
// word that crossed the bus, with the channel (0 A, 1 B, 2 C, 3 D) in `extra`'s low bits. The
// D writes are also captured by the core's own per-blit ring (BlitRecord::destWords); the
// sources exist only here. Pure: no emulator calls.
struct BlitChannelWords
{
    std::vector<AmigaEmulator::BlitWord> a, b, c, d;

    // 'A', 'B', 'C' or 'D'; anything else gives D.
    const std::vector<AmigaEmulator::BlitWord>& Channel(char ch) const;
    bool Empty() const { return a.empty() && b.empty() && c.empty() && d.empty(); }
};

// Splits the record's blitter slots between the frame's blits, which must be in start order:
// each blit owns the blitter slots from its start L-Ref up to the next blit's start (the last
// one, to the end of the frame). `records` is hposCount x vposCount; a slot's L-Ref is
// line * lRefStride + hpos. One entry per blit, in the same order.
std::vector<BlitChannelWords> CollectBlitChannelWords(const std::vector<BlitRecord>& blits,
                                                      const AmigaEmulator::DmaSlotRecord* records,
                                                      int hposCount, int vposCount,
                                                      uint32_t lRefStride);

} // namespace adm::core
