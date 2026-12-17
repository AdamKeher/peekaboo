#include "MemoryHeatmap.h"

#include <algorithm>
#include <map>

namespace adm::core::heat {

const char* AgentKey(int type)
{
    switch (type) {
        case AmigaEmulator::kDmaRecordCpu:
            return "cpu";
        case AmigaEmulator::kDmaRecordCopper:
            return "copper";
        case AmigaEmulator::kDmaRecordAudio:
            return "audio";
        case AmigaEmulator::kDmaRecordBlitter:
            return "blitter";
        case AmigaEmulator::kDmaRecordBitplane:
            return "bitplane";
        case AmigaEmulator::kDmaRecordSprite:
            return "sprite";
        case AmigaEmulator::kDmaRecordDisk:
            return "disk";
        default:
            return nullptr;
    }
}

bool ClassifySlot(const AmigaEmulator::DmaSlotRecord& r, SlotAccess& out)
{
    if (!AgentKey(r.type))
        return false;
    out.addr = r.addr;
    out.agent = static_cast<uint8_t>(r.type);
    switch (r.type) {
        case AmigaEmulator::kDmaRecordCpu:
            out.write = (r.reg & 0x0100) != 0; // wait_cpu_cycle_write records $11xx
            break;
        case AmigaEmulator::kDmaRecordBlitter:
            out.write = (r.extra & 0x0F) == 3; // channel D
            break;
        case AmigaEmulator::kDmaRecordDisk:
            out.write = r.reg == 0x08; // DSKDATR: disk DMA into memory
            break;
        default:
            out.write = false;
            break;
    }
    return true;
}

void MemoryHeat::Reset(uint32_t chipBytes)
{
    m_cells.assign(chipBytes / 2u, Cell{});
    m_lastFrame = 0;
}

int MemoryHeat::AddFrame(const AmigaEmulator::DmaSlotRecord* records, int hposCount, int vposCount,
                         uint64_t frame, bool writesOnly)
{
    if (!records || hposCount <= 0 || vposCount <= 0 || m_cells.empty())
        return 0;
    m_lastFrame = frame;
    const uint32_t stamp = static_cast<uint32_t>(frame + 1);
    const size_t n = static_cast<size_t>(hposCount) * static_cast<size_t>(vposCount);
    int taken = 0;
    SlotAccess a;
    for (size_t i = 0; i < n; ++i) {
        if (!ClassifySlot(records[i], a) || (writesOnly && !a.write))
            continue;
        const uint32_t idx = a.addr >> 1;
        if (idx >= m_cells.size())
            continue;
        Cell& c = m_cells[idx];
        c.frame = stamp;
        c.agent = a.agent;
        c.write = a.write ? 1 : 0;
        ++taken;
    }
    return taken;
}

Summary BucketRecord(const AmigaEmulator::DmaSlotRecord* records, int hposCount, int vposCount,
                     uint32_t start, uint32_t end, uint32_t bucketBytes)
{
    Summary s;
    s.start = start;
    s.end = end;
    s.bucketBytes = std::max<uint32_t>(bucketBytes, 2);
    if (!records || hposCount <= 0 || vposCount <= 0 || end <= start)
        return s;

    std::map<uint32_t, Bucket> buckets;
    const size_t n = static_cast<size_t>(hposCount) * static_cast<size_t>(vposCount);
    SlotAccess a;
    for (size_t i = 0; i < n; ++i) {
        if (!ClassifySlot(records[i], a) || a.addr < start || a.addr >= end)
            continue;
        const uint32_t key = start + (a.addr - start) / s.bucketBytes * s.bucketBytes;
        Bucket& b = buckets[key];
        b.addr = key;
        ++b.byAgent[a.agent];
        if (a.write) {
            ++b.writes;
            ++s.writes;
            ++s.writesByAgent[a.agent];
        } else {
            ++b.reads;
            ++s.reads;
            ++s.readsByAgent[a.agent];
        }
    }
    s.buckets.reserve(buckets.size());
    for (auto& [addr, b] : buckets)
        s.buckets.push_back(b);
    return s;
}

} // namespace adm::core::heat
