#include "BlitSources.h"

#include <algorithm>

namespace adm::core {

const std::vector<AmigaEmulator::BlitWord>& BlitChannelWords::Channel(char ch) const
{
    switch (ch) {
        case 'A':
        case 'a':
            return a;
        case 'B':
        case 'b':
            return b;
        case 'C':
        case 'c':
            return c;
        default:
            return d;
    }
}

std::vector<BlitChannelWords> CollectBlitChannelWords(const std::vector<BlitRecord>& blits,
                                                      const AmigaEmulator::DmaSlotRecord* records,
                                                      int hposCount, int vposCount,
                                                      uint32_t lRefStride)
{
    std::vector<BlitChannelWords> out(blits.size());
    if (blits.empty() || !records || hposCount <= 0 || vposCount <= 0 || lRefStride == 0)
        return out;

    const int cols = std::min<int>(hposCount, static_cast<int>(lRefStride));
    size_t owner = 0; // the blit that owns the slot being looked at
    for (int line = 0; line < vposCount; ++line) {
        const AmigaEmulator::DmaSlotRecord* row = &records[static_cast<size_t>(line) * hposCount];
        for (int cc = 0; cc < cols; ++cc) {
            const auto& r = row[cc];
            if (r.type != AmigaEmulator::kDmaRecordBlitter)
                continue;
            const uint32_t lRef = static_cast<uint32_t>(line) * lRefStride + cc;
            if (lRef < blits[0].startCycle)
                continue; // a blit begun in the frame before
            while (owner + 1 < blits.size() && lRef >= blits[owner + 1].startCycle)
                ++owner;
            AmigaEmulator::BlitWord w{};
            w.addr = r.addr;
            w.val = static_cast<uint16_t>(r.dat);
            switch (r.extra & 0x0F) {
                case 0:
                    out[owner].a.push_back(w);
                    break;
                case 1:
                    out[owner].b.push_back(w);
                    break;
                case 2:
                    out[owner].c.push_back(w);
                    break;
                case 3:
                    out[owner].d.push_back(w);
                    break;
                default:
                    break;
            }
        }
    }
    return out;
}

} // namespace adm::core
