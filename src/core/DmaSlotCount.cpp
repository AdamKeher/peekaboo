#include "DmaSlotCount.h"

#include <algorithm>
#include <cctype>

namespace adm::core {

void DmaSlotTally::Add(int type)
{
    switch (type) {
        case dmarec::Copper:
            ++copper;
            break;
        case dmarec::Blitter:
            ++blitter;
            break;
        case dmarec::Cpu:
            ++cpu;
            break;
        case dmarec::Bitplane:
            ++bitplane;
            break;
        case dmarec::Sprite:
            ++sprite;
            break;
        case dmarec::Disk:
            ++disk;
            break;
        case dmarec::Audio:
            ++audio;
            break;
        case dmarec::Refresh:
            ++refresh;
            break;
        case dmarec::Conflict:
            ++conflict;
            break;
        default:
            ++idle;
            break;
    }
}

void DmaSlotTally::Add(const DmaSlotTally& o)
{
    copper += o.copper;
    blitter += o.blitter;
    cpu += o.cpu;
    bitplane += o.bitplane;
    sprite += o.sprite;
    disk += o.disk;
    audio += o.audio;
    refresh += o.refresh;
    conflict += o.conflict;
    idle += o.idle;
}

uint32_t DmaSlotTally::Used() const
{
    return copper + blitter + cpu + bitplane + sprite + disk + audio + refresh + conflict;
}

DmaSlotTally CountDmaSlots(const std::function<int(int line, int hpos)>& typeAt, int hposCount,
                           BeamPoint from, BeamPoint to, int lineCC,
                           std::vector<std::pair<int, DmaSlotTally>>* perLine)
{
    DmaSlotTally total;
    if (!(from < to) || hposCount <= 0)
        return total;
    // The record starts at line 0: a line before it is not in the frame.
    for (int line = std::max(from.line, 0); line <= to.line; ++line) {
        const int h0 = line == from.line ? from.hpos : 0;
        const int h1 = line == to.line ? std::min(to.hpos, hposCount) : hposCount;
        DmaSlotTally row;
        for (int h = std::max(0, h0); h < h1; ++h) {
            const int type = typeAt(line, h);
            if (h >= lineCC && type == dmarec::None)
                continue; // past the end of the line: not a slot at all
            row.Add(type);
        }
        if (row.Total() == 0)
            continue;
        total.Add(row);
        if (perLine)
            perLine->emplace_back(line, row);
    }
    return total;
}

namespace {

bool SameName(const std::string& a, const std::string& b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::toupper(static_cast<unsigned char>(x)) ==
                      std::toupper(static_cast<unsigned char>(y));
           });
}

} // namespace

int FindRegMark(const std::vector<RegLogEntry>& writes, const RegMark& mark, BeamPoint after,
                bool strictlyAfter)
{
    int seen = 0;
    for (size_t i = 0; i < writes.size(); ++i) {
        const RegLogEntry& w = writes[i];
        const BeamPoint at{w.line, w.clock};
        if (at < after || (strictlyAfter && at == after))
            continue;
        if (mark.offset ? (w.reg & 0x1FE) != (*mark.offset & 0x1FE) : !SameName(w.name, mark.name))
            continue;
        if (mark.value && w.value != *mark.value)
            continue;
        if (++seen == std::max(1, mark.nth))
            return static_cast<int>(i);
    }
    return -1;
}

} // namespace adm::core
