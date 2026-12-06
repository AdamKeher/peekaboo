#pragma once

#include <utility>
#include <vector>

#include "AmigaEmulator.h"
#include "ArMemoryAccess.h"

namespace adm::core {

// Points `mem` at the emulator's current memory map and wires the chipset/CIA hooks that
// cannot be reached through a host pointer. Every consumer of ArMemoryAccess needs exactly
// this - the AR console, the GDB server and the memory-lock resolver - so it lives here
// rather than being reimplemented per call site with subtly different hooks.
//
// Reads come from side-effect-free snapshots (reading CIA ICR on the real chip clears it, and
// a debugger read must not); writes go straight to the chip.
inline void BuildEmulatorMemoryAccess(ArMemoryAccess& mem, adm::AmigaEmulator* emu)
{
    std::vector<ArMemoryAccess::Region> regions;
    if (emu) {
        for (const auto& r : emu->GetMemoryRegions())
            regions.push_back({r.hostPtr, r.amigaAddr, r.size, r.name, r.writable});
    }
    mem.SetRegions(std::move(regions));

    mem.readCustomReg = [emu](uint32_t offset, uint16_t& out) {
        return emu && emu->ReadCustomRegisterWord(offset, out);
    };
    mem.writeCustomReg = [emu](uint32_t offset, uint16_t value) {
        return emu && emu->WriteCustomRegister(ArMemoryAccess::kCustomBase + offset, value);
    };
    mem.readCiaReg = [emu](bool chipB, int reg, uint8_t& out) {
        return emu && emu->ReadCIARegisterByte(chipB, reg, out);
    };
    mem.writeCiaReg = [emu](bool chipB, int reg, uint8_t value) {
        if (!emu)
            return false;
        // CIA-A answers on odd addresses ($BFE001 + reg*$100), CIA-B on even ($BFD000 + ...).
        const uint32_t addr = chipB ? (0xBFD000u + static_cast<uint32_t>(reg) * 0x100u)
                                    : (0xBFE001u + static_cast<uint32_t>(reg) * 0x100u);
        return emu->WriteCIARegister(addr, value);
    };
}

} // namespace adm::core
