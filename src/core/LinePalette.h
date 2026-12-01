#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "AmigaEmulator.h"

namespace adm::core {

// The colour registers as each scanline of a frame showed them - what a copper list that
// rewrites the palette down the screen does, a line at a time. The Exocet video draws it as a
// strip beside the picture.
//
// OCS/ECS: COLOR00-31, 12 bits each ($0RGB). An AGA bank (BPLCON3) or low nibble (LOCT) is not
// followed.
constexpr int kColourRegisters = 32;
using ColourRegisters = std::array<uint16_t, kColourRegisters>;

// `lines[v]` is the palette line `v` was drawn with, sampled where the beam is at colour clock
// `sampleCck` on it: a write before that point on the line counts for the line, one at or after
// it from the next line on. `start` is the palette the frame began with (the last frame's end),
// `writes` the frame's custom-register writes - CPU and copper both, any register; only the
// colour ones are read - in the order they happened. `lineCount` lines are filled.
void PaletteByLine(const ColourRegisters& start, const AmigaEmulator::RegWriteEvent* writes,
                   int count, int sampleCck, int lineCount, std::vector<ColourRegisters>& lines);

} // namespace adm::core
