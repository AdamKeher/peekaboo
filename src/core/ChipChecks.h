#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm::core::chipcheck {

// One chipset-check finding as the core keeps it (patch 1500, adm_cc_entry_t): UAE's access
// validator's verdict on a register access, counted per (kind, register, instruction, CPU or
// Copper, direction). Must match the core's layout exactly; the core refuses a mismatched size.
struct RawEntry
{
    uint32_t pc;         // instruction address: the CPU's, or the Copper MOVE's
    uint32_t addr;       // the address accessed (PointerBeyondChip: the pointer value)
    uint32_t count;      // times seen
    uint32_t firstFrame; // the core's vsync counter
    uint32_t lastFrame;
    uint16_t reg;   // custom register offset ($000-$1FE), or a CIA address's low 16 bits
    uint16_t value; // value written (UnusedBits: the stray bits)
    uint8_t kind;   // Kind
    uint8_t source; // 0 CPU, 1 Copper
    uint8_t size;   // access size in bytes
    uint8_t write;  // 1 write, 0 read
};
static_assert(sizeof(RawEntry) == 28, "RawEntry must match adm_cc_entry_t (28 bytes)");

inline constexpr int kMaxEntries = 256; // the core's table size

enum Kind : uint8_t {
    Mirror = 1,        // a custom register reached through a mirror of $DFF000
    Absent,            // a register this chipset (OCS/ECS/AGA) does not have
    WriteReadOnly,     // a write to a read-only register
    ReadWriteOnly,     // a read of a write-only register (reads back bus noise)
    UnusedBits,        // bits set that the register does not implement
    PointerBeyondChip, // a DMA pointer set past the end of chip RAM
    ByteWrite,         // a byte write to a custom register
    ByteRead,          // a byte read of a custom register
    Unaligned,         // a word access at an odd register address (68020+)
    InvalidCia,        // a CIA address that selects neither CIA properly
    CiaWord,           // a word access to a CIA
};

// Stable lower-camel key for JSON; "unknown" for a kind this build does not know.
const char* KindKey(int kind);
// Short title for the window and console: "Byte write", "Read of write-only register"...
const char* KindTitle(int kind);
// One line on why it matters.
const char* KindWhy(int kind);
inline bool IsCiaKind(int kind) { return kind == InvalidCia || kind == CiaWord; }

// Names a custom register offset ("BPLCON0"); empty when unknown.
using RegNameFn = std::function<std::string(uint16_t reg)>;

// "BPLCON0 ($100)" for a custom register, "$BFE001" for a CIA address.
std::string RegisterLabel(const RawEntry& e, const RegNameFn& name);
// What happened, in one line: "byte write $12 to BPLCON0 ($100)".
std::string Describe(const RawEntry& e, const RegNameFn& name);
// "frame 202" or "frames 202-310".
std::string FramesLabel(const RawEntry& e);

struct Report
{
    bool on = false;
    std::vector<RawEntry> entries; // the core's order: first seen first
    uint32_t dropped = 0;          // findings that did not fit the table
};

// Most frequent first; ties keep first-seen order.
void SortByCount(std::vector<RawEntry>& entries);

// The MCP shape: on, total, dropped, byKind counts, and up to `limit` findings (most frequent
// first) with kind, title, register, source, pc, count, frames, value and a description.
// `describePc` (optional) adds "where": symbol + disassembly for a CPU pc.
nlohmann::json ToJson(const Report& r, const RegNameFn& name,
                      const std::function<std::string(uint32_t)>* describePc, size_t limit);

} // namespace adm::core::chipcheck
