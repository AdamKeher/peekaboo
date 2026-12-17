#pragma once

// Addresses to query an ELF debug reader at: a few fixed ones, plus the functions the same
// ELF's symbol table names (so a real program's ranges get looked up, not just empty space).

#include "../../src/core/DebugSymbols.h"

#include <cstdint>
#include <span>
#include <vector>

namespace adm::fuzz {

inline std::vector<uint32_t> ElfQueryAddresses(std::span<const uint8_t> elf)
{
    std::vector<uint32_t> addrs = {0x0, 0x2, 0x10, 0x100, 0x1000, 0x8000, 0x10000, 0xFFFFFFFE};
    adm::core::DebugSymbols symbols;
    if (symbols.LoadFromElf(elf)) {
        size_t n = 0;
        for (const auto& f : symbols.Functions()) {
            if (++n > 64)
                break;
            addrs.push_back(f.address);
            addrs.push_back(f.address + 2);
            if (f.size > 2)
                addrs.push_back(f.address + f.size - 2);
        }
    }
    return addrs;
}

} // namespace adm::fuzz
