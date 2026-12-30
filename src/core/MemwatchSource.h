#pragma once

#include <cstdint>
#include <string_view>

// Maps a UAE memwatch access mask (the `accessmask` of the access that triggered a
// watchpoint hit) to a short agent name. Bit values mirror MW_MASK_* in the core's
// debug.h. Returns nullptr when the mask is 0 (older cores don't report it).
//
// This matters because a watchpoint stops at the next CPU instruction boundary, so the
// hit's `pc` is the CPU instruction that was running — which, for a Copper/Blitter/DMA
// write, is NOT the writer. Naming the real agent avoids blaming an unrelated MOVEM/LEA.
namespace adm::core {

inline const char* MemwatchSourceName(uint32_t m)
{
    if (m == 0)
        return nullptr;
    if (m & 0x00000001u)
        return "CPU (fetch)";
    if (m & 0x00000002u)
        return "CPU (read)";
    if (m & 0x00000004u)
        return "CPU (write)";
    if (m & 0x000001F8u)
        return "Blitter";
    if (m & 0x00000200u)
        return "Copper";
    if (m & 0x00000400u)
        return "Disk DMA";
    if (m & 0x00007800u)
        return "Audio DMA";
    if (m & 0x007F8000u)
        return "Bitplane DMA";
    if (m & 0x7F800000u)
        return "Sprite DMA";
    return nullptr;
}

// The mask behind one of UAE's memwatch source tokens ("CPU", "COP", "BLT", "DMA", "ALL", "DSK",
// ...: debug.c memwatch_access_masks[]), the access source a watchpoint is set with. 0 for a
// token UAE doesn't know.
inline uint32_t MemwatchSourceMask(std::string_view token)
{
    struct Name
    {
        std::string_view name;
        uint32_t mask;
    };
    static constexpr Name kNames[] = {
        {"ALL", 0x7FFFFFFFu},   {"NONE", 0x80000000u},  {"DMA", 0x7FFFFFF8u},
        {"BLT", 0x000001F8u},   {"BLTD", 0x000001C0u},  {"AUD", 0x00007800u},
        {"BPL", 0x007F8000u},   {"SPR", 0x7F800000u},   {"CPU", 0x00000007u},
        {"CPUD", 0x00000006u},  {"CPUI", 0x00000001u},  {"CPUDR", 0x00000002u},
        {"CPUDW", 0x00000004u}, {"COP", 0x00000200u},   {"BLTA", 0x00000008u},
        {"BLTB", 0x00000010u},  {"BLTC", 0x00000020u},  {"BLTDN", 0x00000040u},
        {"BLTDL", 0x00000080u}, {"BLTDF", 0x00000100u}, {"DSK", 0x00000400u},
        {"AUD0", 0x00000800u},  {"AUD1", 0x00001000u},  {"AUD2", 0x00002000u},
        {"AUD3", 0x00004000u},
    };
    for (const auto& n : kNames) {
        if (n.name == token)
            return n.mask;
    }
    return 0;
}

} // namespace adm::core
