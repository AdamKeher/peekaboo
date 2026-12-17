#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "AmigaEmulator.h"

namespace adm::core::heat {

// Who touched chip RAM, read off the core's DMA record (one slot per colour clock: owner,
// register, address). The agent is the record's own DMARECORD_* type, so the UI's DMA palette
// (ui/DmaColors.h) colours it directly: 2 CPU, 3 Copper, 4 audio, 5 blitter, 6 bitplane,
// 7 sprite, 8 disk. Refresh and conflict slots carry no memory access and are skipped. The CPU's
// chip accesses are in the record only while the CPU runs cycle-exact.
inline constexpr int kAgentSlots = 9; // indexed by DMARECORD_* type; 0, 1 unused

// Lower-case key for JSON ("cpu", "copper", ...); nullptr for a type that is not an agent.
const char* AgentKey(int type);

struct SlotAccess
{
    uint32_t addr = 0;
    uint8_t agent = 0; // DMARECORD_* type
    bool write = false;
};

// Classifies one record slot. Writes are the CPU's (register $11xx), the blitter's D channel
// (`extra` channel 3) and disk DMA into memory (DSKDATR, $08); every other agent only reads.
// False for a slot that is not a memory access.
bool ClassifySlot(const AmigaEmulator::DmaSlotRecord& r, SlotAccess& out);

// The Memory Map overlay's accumulator: for every chip-RAM word, the frame it was last
// touched, by which agent, and whether that touch was a write. Frames are folded in one record
// at a time as the emulator produces them; a frame the host never saw (turbo, a UI hitch)
// simply leaves no mark.
class MemoryHeat
{
public:
    struct Cell
    {
        uint32_t frame = 0; // low 32 bits of (frame + 1); 0 = never touched
        uint8_t agent = 0;
        uint8_t write = 0;
    };

    // Sizes the map for [0, chipBytes) and forgets everything.
    void Reset(uint32_t chipBytes);
    uint32_t ChipBytes() const { return static_cast<uint32_t>(m_cells.size()) * 2u; }

    // Folds one frame's record in. `writesOnly` ignores reads, so the map keeps the last write.
    // Returns the number of chip accesses taken.
    int AddFrame(const AmigaEmulator::DmaSlotRecord* records, int hposCount, int vposCount,
                 uint64_t frame, bool writesOnly);

    // The cell for a chip address (its word); nullptr outside the map.
    const Cell* At(uint32_t addr) const
    {
        const uint32_t idx = addr >> 1;
        return idx < m_cells.size() ? &m_cells[idx] : nullptr;
    }

    // Frames since the cell was last touched (0 = in frame `nowFrame`); UINT32_MAX if never.
    // One helper so the overlay and the tooltip agree.
    static uint32_t Age(const Cell& c, uint64_t nowFrame)
    {
        if (c.frame == 0)
            return UINT32_MAX;
        return static_cast<uint32_t>(nowFrame + 1) - c.frame;
    }

    uint64_t LastFrame() const { return m_lastFrame; }

private:
    std::vector<Cell> m_cells;
    uint64_t m_lastFrame = 0;
};

// One frame's record bucketed over [start, end), for get_memory_heatmap.
struct Bucket
{
    uint32_t addr = 0;
    uint32_t reads = 0, writes = 0;
    std::array<uint32_t, kAgentSlots> byAgent{};
};

struct Summary
{
    uint32_t start = 0, end = 0, bucketBytes = 0;
    uint32_t reads = 0, writes = 0;
    std::array<uint32_t, kAgentSlots> readsByAgent{}, writesByAgent{};
    std::vector<Bucket> buckets; // only the buckets something touched, in address order
};

Summary BucketRecord(const AmigaEmulator::DmaSlotRecord* records, int hposCount, int vposCount,
                     uint32_t start, uint32_t end, uint32_t bucketBytes);

} // namespace adm::core::heat
