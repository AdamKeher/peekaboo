// An ELF's inlined-subroutine scopes (.debug_info DW_TAG_inlined_subroutine), as the call stack
// and source stepper show them.

#include "../../src/core/DebugInline.h"
#include "../FuzzTarget.h"
#include "ElfQueries.h"

#include <span>

PEEKABOO_FUZZ_TARGET(elf_inline)
{
    const std::span<const uint8_t> elf(data, size);
    adm::core::DebugInline inlines;
    if (!inlines.LoadFromElf(elf))
        return 0;
    (void)inlines.ScopeCount();
    for (const uint32_t pc : adm::fuzz::ElfQueryAddresses(elf)) {
        (void)inlines.ResolveInlineStack(pc);
        (void)inlines.ResolveInlineLevels(pc);
    }
    return 0;
}
