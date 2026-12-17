#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace adm::core {

// CPU wait attribution (core 1.113.0, patch 1490). In cycle-exact mode the core charges every
// colour clock the 68000 waits for the chip bus to whoever held the slot, to the line and
// colour clock, to the kind of access and to the waiting instruction. This header mirrors the
// core's per-frame record and turns it into a report. Pure: no emulator calls, so it is tested.
namespace cpuwait {

constexpr int kLines = 320;
constexpr int kHpos = 232;
constexpr int kPcs = 1024;
constexpr int kOwners = 16;

// Byte for byte the core's adm_cw_frame_t. `size` carries the core's sizeof, so a layout change
// on one side is refused rather than misread.
struct RawFrame
{
    uint32_t size;
    uint32_t frame;
    uint32_t complete;
    uint32_t lines;
    uint32_t accesses;
    uint32_t waited;
    uint32_t waitCck;
    uint32_t kindCck[4]; // [1] data read, [2] instruction fetch, [3] write
    uint32_t ownerCck[kOwners];
    uint32_t pcUsed;
    uint32_t pcOtherCck;
    uint32_t pc[kPcs]; // instruction address + 1; 0 = empty slot
    uint32_t pcCck[kPcs];
    uint16_t lineCck[kLines];
    uint8_t map[kLines * kHpos]; // owner code per colour clock; 0 = no wait
};
static_assert(sizeof(RawFrame) == 83188, "must match the core's adm_cw_frame_t");

// Who held the slot the CPU wanted. The core's codes.
enum Owner : uint8_t {
    None = 0,
    Bitplane = 1,
    Refresh = 2,
    Strobe = 3,
    Disk = 4,
    Audio = 5,
    Sprite = 6,
    Copper = 7,
    Blitter = 8,
    BlitterNasty = 9, // the blitter, with BLTPRI set in DMACON
    OtherDma = 10,
    Cpu = 11,
    Unknown = 15,
};

// "Blitter (BLTPRI)", "Bitplane", ... ; "?" for a code the core does not use.
const char* OwnerName(uint8_t code);
// Short machine name for JSON keys: "blitterNasty", "bitplane", ...
const char* OwnerKey(uint8_t code);
// The DMARECORD_* channel whose colour an owner is drawn in (ui/DmaColors.h), 0 for none.
int OwnerDmaRecordType(uint8_t code);

} // namespace cpuwait

struct CpuWaitPc
{
    uint32_t pc = 0;
    uint32_t cck = 0;
};

// One frame of CPU waits, summarised.
struct CpuWaitReport
{
    bool complete = false; // a whole frame; false = the frame so far
    uint32_t frame = 0;
    uint32_t lines = 0;
    uint32_t accesses = 0; // CPU chip-bus accesses that went through the arbiter
    uint32_t waited = 0;   // ... of those that had to wait
    uint32_t waitCck = 0;
    uint32_t dataReadCck = 0;
    uint32_t fetchCck = 0;
    uint32_t writeCck = 0;
    std::array<uint32_t, cpuwait::kOwners> ownerCck{};
    std::vector<CpuWaitPc> topPcs; // most colour clocks first
    uint32_t pcOtherCck = 0;       // waits the core could not charge to a PC (its table was full)
    std::vector<uint16_t> lineCck; // per line, `lines` entries
    std::vector<uint8_t> map;      // lines x cpuwait::kHpos owner codes

    uint8_t OwnerAt(int line, int hpos) const;
    // Colour clocks in the frame: lines x 227, the share of the bus the CPU lost.
    double WaitShareOfFrame() const;
};

// Summarises a raw frame. False if `raw.size` is not this build's layout. `maxPcs` caps topPcs.
bool SummarizeCpuWaits(const cpuwait::RawFrame& raw, size_t maxPcs, CpuWaitReport& out);

struct CpuWaitJsonOptions
{
    bool lines = false; // include per-line totals
    bool spans = false; // include the map as per-line runs [hstart, hend, owner]
};
// get_cpu_waits' answer. `describe` names an address (disassembly or symbol), may be null.
nlohmann::json CpuWaitsToJson(const CpuWaitReport& r, const CpuWaitJsonOptions& opt,
                              const std::function<std::string(uint32_t pc)>* describe);

} // namespace adm::core
