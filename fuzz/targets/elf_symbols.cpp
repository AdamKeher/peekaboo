// An ELF's symbol table (.symtab / .strtab) as the Symbols window and pc -> function use it,
// and the section reader attach_symbols uses to place a program by its bytes.

#include "../../src/core/DebugSymbols.h"
#include "../../src/core/SymbolAttach.h"
#include "../FuzzTarget.h"

#include <span>
#include <string>
#include <vector>

PEEKABOO_FUZZ_TARGET(elf_symbols)
{
    using namespace adm::core;
    const std::span<const uint8_t> elf(data, size);
    DebugSymbols symbols;
    if (symbols.LoadFromElf(elf)) {
        size_t n = 0;
        for (const auto& s : symbols.AllSymbols()) {
            if (++n > 256)
                break;
            (void)symbols.ResolvePc(s.address);
            (void)symbols.ResolvePc(s.address + s.size);
        }
    }
    std::vector<ElfSectionBytes> sections;
    std::string error;
    (void)ReadElfSectionBytes(elf, sections, error);
    return 0;
}
