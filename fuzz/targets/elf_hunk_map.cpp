// An ELF matched against the hunk executable made from it (ElfHunkMap): the section-to-hunk
// map, relocation to a seglist, and the address translations GDB and the debugger use.
// Input: a 32-bit ELF length, the ELF, then the executable.

#include "../../src/core/ElfHunkMap.h"
#include "../../src/core/SegListResolver.h"
#include "../FuzzInput.h"
#include "../FuzzTarget.h"

#include <string>
#include <vector>

PEEKABOO_FUZZ_TARGET(elf_hunk_map)
{
    using namespace adm::core;
    adm::fuzz::FuzzInput in(data, size);
    const auto elf = in.Sized();
    const auto exe = in.Rest();

    ElfHunkMap map;
    std::string error;
    if (!map.BuildFromBytes(elf, exe, error))
        return 0;
    (void)map.DescribeSections();
    (void)map.AddSymbolFileArgs();

    std::vector<AmigaSegment> segments;
    uint32_t base = 0x00C00000;
    for (const auto& section : map.Sections()) {
        segments.push_back({base, section.size});
        base += (section.size + 15) & ~15u;
        if (segments.size() > 64)
            break;
    }
    if (map.Relocate(segments, error)) {
        (void)map.QOffsetsReply();
        (void)map.AddSymbolFileArgs();
        for (const auto& section : map.Sections()) {
            if (const auto rt = map.ToRuntime(section.linkAddr))
                (void)map.ToLink(*rt);
            (void)map.ToRuntime(section.linkAddr + section.size);
        }
    }
    return 0;
}
