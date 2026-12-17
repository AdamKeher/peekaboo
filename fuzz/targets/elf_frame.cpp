// An ELF's call-frame information (.debug_frame) and the live call-stack unwinder over it. The
// "machine" the unwinder reads is the input itself, wrapped round, so a stack full of
// plausible return addresses and a stack full of junk both happen.

#include "../../src/core/DebugFrame.h"
#include "../../src/core/DebugInline.h"
#include "../../src/core/DebugLines.h"
#include "../../src/core/DebugSymbols.h"
#include "../../src/core/StackUnwinder.h"
#include "../FuzzTarget.h"
#include "ElfQueries.h"

#include <span>

PEEKABOO_FUZZ_TARGET(elf_frame)
{
    using namespace adm::core;
    const std::span<const uint8_t> elf(data, size);
    DebugFrame frames;
    if (!frames.LoadFromElf(elf))
        return 0;
    DebugSymbols symbols;
    symbols.LoadFromElf(elf);
    DebugLines lines;
    lines.LoadFromElf(elf);
    DebugInline inlines;
    inlines.LoadFromElf(elf);

    const auto readLong = [&](uint32_t addr, uint32_t& out) {
        if (size < 4 || (addr & 1))
            return false;
        const size_t at = addr % (size - 3);
        out = (uint32_t(data[at]) << 24) | (uint32_t(data[at + 1]) << 16) |
              (uint32_t(data[at + 2]) << 8) | uint32_t(data[at + 3]);
        return true;
    };

    for (const uint32_t pc : adm::fuzz::ElfQueryAddresses(elf)) {
        CfiRow row;
        (void)frames.Covers(pc);
        (void)frames.ResolveRow(pc, row);

        UnwindInputs in;
        in.regs.pc = pc;
        for (size_t r = 0; r < in.regs.reg.size(); ++r)
            in.regs.reg[r] = static_cast<uint32_t>(0x1000 + r * 0x40);
        in.readLong = readLong;
        in.frames = &frames;
        in.symbols = &symbols;
        in.lines = &lines;
        in.inlines = &inlines;
        const auto result = StackUnwinder::Unwind(in);
        (void)DescribeUnwindStop(result, "fuzz");
    }
    return 0;
}
