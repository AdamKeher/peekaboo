// An ELF's DWARF line table (.debug_line, v2-v5) as the source view and breakpoints use it.

#include "../../src/core/DebugLines.h"
#include "../FuzzTarget.h"

#include <span>
#include <string>
#include <vector>

PEEKABOO_FUZZ_TARGET(elf_lines)
{
    adm::core::DebugLines lines;
    if (!lines.LoadFromElf(std::span<const uint8_t>(data, size)))
        return 0;
    size_t n = 0;
    lines.ForEachRange([&](uint32_t lo, uint32_t hi, uint32_t, uint32_t) {
        if (++n > 256)
            return;
        (void)lines.ResolveLine(lo);
        (void)lines.RowAt(hi > lo ? hi - 1 : lo);
    });
    const std::vector<std::string> files = lines.Files();
    size_t f = 0;
    for (const auto& file : files) {
        if (++f > 16)
            break;
        const auto withCode = lines.LinesWithCode(file);
        if (!withCode.empty())
            (void)lines.ResolveLineToAddresses(file, withCode.front());
        (void)lines.ResolveLineToAddresses(file, 1, false, 50);
    }
    (void)lines.ResolveUnitFile(0, 1);
    return 0;
}
