#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm::core::smc {

// One self-modifying-code finding as the core keeps it (patch 1510, adm_smc_entry_t): writes
// that landed on code the CPU had run, counted per (kind, source, writing instruction) - per
// 64 KB of address for DMA. Must match the core's layout exactly; the core refuses a mismatch.
struct RawEntry
{
    uint32_t pc;        // the writing instruction (CPU); 0 for DMA
    uint32_t firstAddr; // the first word overwritten
    uint32_t lo, hi;    // lowest and highest word overwritten
    uint32_t count;     // words overwritten
    uint32_t firstFrame;
    uint32_t lastFrame;
    uint16_t value; // the first value written there
    uint8_t kind;   // Kind
    uint8_t source; // Source
};
static_assert(sizeof(RawEntry) == 32, "RawEntry must match adm_smc_entry_t (32 bytes)");

inline constexpr int kMaxEntries = 256; // the core's table size

enum Kind : uint8_t {
    OverwroteCode = 1, // a write onto a word that ran since it was last written
    PatchedPrefetch,   // a CPU write onto the word after the writing instruction (prefetched)
};
enum Source : uint8_t { Cpu = 0, Blitter, Disk };

const char* KindKey(int kind);   // "overwroteCode", "patchedPrefetch"
const char* KindTitle(int kind); // "Overwrote code that ran"...
const char* KindWhy(int kind);
const char* SourceName(int source); // "CPU", "Blitter", "Disk DMA"
const char* SourceKey(int source);  // "cpu", "blitter", "disk"

// "$020000" or "$020000-$0207FE".
std::string RangeLabel(const RawEntry& e);
// "frame 202" or "frames 202-310".
std::string FramesLabel(const RawEntry& e);
// What happened, in one line: "wrote 512 words over code that ran, $020000-$0203FE".
std::string Describe(const RawEntry& e);

struct Report
{
    bool on = false;
    std::vector<RawEntry> entries; // the core's order: first seen first
    uint32_t dropped = 0;          // findings that did not fit the table
    uint32_t codeWords = 0;        // words marked as having run, right now
};

// Most words first; ties keep first-seen order.
void SortByCount(std::vector<RawEntry>& entries);

// The MCP shape: on, codeWords, findings, words, dropped, byKind, and up to `limit` findings
// (most words first). `describePc` (optional) adds "where" for a CPU writer.
nlohmann::json ToJson(const Report& r, const std::function<std::string(uint32_t)>* describePc,
                      size_t limit);

} // namespace adm::core::smc
