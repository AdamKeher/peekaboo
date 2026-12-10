#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "AmigaEmulator.h"
#include "ArMemoryAccess.h"
#include "ExecIntrospect.h"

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

// Byte and long readers over the emulator's memory map, for the exec walkers (ExecIntrospect.h),
// the library-call tracer and the DOS breakpoints. The region table is snapshotted once per call:
// the tools that use these do a bounded walk, and re-reading the map per byte would dominate the
// cost. `emu` may be null: nothing is then mapped.
inline exec::Readers MakeEmulatorExecReaders(adm::AmigaEmulator* emu)
{
    auto regions = std::make_shared<std::vector<adm::AmigaEmulator::MemoryRegion>>();
    if (emu)
        *regions = emu->GetMemoryRegions();

    auto find = [regions](uint32_t addr) -> const uint8_t* {
        for (const auto& r : *regions)
            if (r.hostPtr && addr >= r.amigaAddr && addr - r.amigaAddr < r.size)
                return r.hostPtr + (addr - r.amigaAddr);
        return nullptr;
    };

    exec::Readers readers;
    readers.readByte = [find](uint32_t addr, bool& ok) -> uint8_t {
        const uint8_t* p = find(addr);
        ok = p != nullptr;
        return ok ? *p : uint8_t{0};
    };
    readers.readLong = [find](uint32_t addr, bool& ok) -> uint32_t {
        uint32_t v = 0;
        ok = true;
        for (int i = 0; i < 4; ++i) {
            const uint8_t* p = find(addr + static_cast<uint32_t>(i));
            if (!p) {
                ok = false;
                return 0;
            }
            v = (v << 8) | *p;
        }
        return v;
    };
    readers.isMapped = [find](uint32_t addr) { return find(addr) != nullptr; };
    return readers;
}

} // namespace adm::core
