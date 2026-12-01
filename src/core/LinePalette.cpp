#include "LinePalette.h"

#include <algorithm>

namespace adm::core {

namespace {

constexpr uint16_t kColor00 = 0x180;
constexpr uint16_t kColor31 = 0x1BE;

// A beam position as one number that orders a frame's writes: a line is under 512 colour
// clocks, so the line in the high part and the clock in the low one never meet
constexpr uint32_t Key(uint32_t vpos, uint32_t hpos) { return vpos * 512u + hpos; }

} // namespace

void PaletteByLine(const ColourRegisters& start, const AmigaEmulator::RegWriteEvent* writes,
                   int count, int sampleCck, int lineCount, std::vector<ColourRegisters>& lines)
{
    lines.assign(static_cast<size_t>(std::max(0, lineCount)), start);
    if (lineCount <= 0)
        return;
    const uint32_t sample = static_cast<uint32_t>(std::clamp(sampleCck, 0, 511));
    ColourRegisters live = start;
    int i = 0;
    for (int v = 0; v < lineCount; ++v) {
        const uint32_t until = Key(static_cast<uint32_t>(v), sample);
        for (; writes && i < count && Key(writes[i].vpos, writes[i].hpos) < until; ++i) {
            const uint16_t reg = writes[i].reg & 0x1FE;
            if (reg >= kColor00 && reg <= kColor31)
                live[static_cast<size_t>((reg - kColor00) / 2)] =
                    static_cast<uint16_t>(writes[i].value & 0x0FFF);
        }
        lines[static_cast<size_t>(v)] = live;
    }
}

} // namespace adm::core
