#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "RegLogSnapshot.h"

namespace adm::core {

/**
 * @brief Chip-bus slots by owner over a stretch of one frame (get_dma_slots).
 *
 * The core's DMA record names the owner of every colour-clock slot of the frame. Summed between
 * two marks - typically two register writes a program makes around a phase of its own, such as
 * COLOR00 or the no-op $DFF1FE - it turns "how much did the blitter take from the plot" into a
 * count instead of an argument.
 */

// PuAE's DMARECORD_* owner types (debug.h), which AmigaEmulator::DmaRecordType mirrors.
namespace dmarec {
constexpr int None = 0;
constexpr int Refresh = 1;
constexpr int Cpu = 2;
constexpr int Copper = 3;
constexpr int Audio = 4;
constexpr int Blitter = 5;
constexpr int Bitplane = 6;
constexpr int Sprite = 7;
constexpr int Disk = 8;
constexpr int Conflict = 9;
} // namespace dmarec

struct DmaSlotTally
{
    uint32_t copper = 0;
    uint32_t blitter = 0;
    uint32_t cpu = 0;
    uint32_t bitplane = 0;
    uint32_t sprite = 0;
    uint32_t disk = 0;
    uint32_t audio = 0;
    uint32_t refresh = 0;
    uint32_t conflict = 0;
    uint32_t idle = 0;

    void Add(int type);
    void Add(const DmaSlotTally& o);
    uint32_t Used() const;
    uint32_t Total() const { return Used() + idle; }
};

// A raster position: scanline and colour clock (UAE hpos), ordered in beam order.
struct BeamPoint
{
    int line = 0;
    int hpos = 0;
};
inline bool operator<(BeamPoint a, BeamPoint b)
{
    return a.line != b.line ? a.line < b.line : a.hpos < b.hpos;
}
inline bool operator==(BeamPoint a, BeamPoint b) { return a.line == b.line && a.hpos == b.hpos; }

// Counts the slots in [from, to). typeAt(line, hpos) returns the DMARECORD_* type of a slot.
// A line has `lineCC` slots (227 on PAL); a slot past that is counted only when something used
// it, which is what a long NTSC line looks like. perLine, when given, receives one tally per
// line touched.
DmaSlotTally CountDmaSlots(const std::function<int(int line, int hpos)>& typeAt, int hposCount,
                           BeamPoint from, BeamPoint to, int lineCC,
                           std::vector<std::pair<int, DmaSlotTally>>* perLine = nullptr);

// A register write that marks a phase boundary: the nth write (1-based) to a register, by
// offset or by name, optionally only writes of `value`.
struct RegMark
{
    std::optional<uint16_t> offset; // 0x000-0x1FE
    std::string name;               // "COLOR00"; compared case-insensitively
    std::optional<uint16_t> value;
    int nth = 1;
};

// Index into `writes` (beam order) of the mark's nth match at or after `after` (strictly after
// when `strictlyAfter`), or -1.
int FindRegMark(const std::vector<RegLogEntry>& writes, const RegMark& mark, BeamPoint after,
                bool strictlyAfter);

} // namespace adm::core
