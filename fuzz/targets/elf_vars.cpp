// An ELF's variables and types (.debug_info, DWARF 5) and the evaluator behind PRINT, Locals
// and the MCP variable tools: every local in scope at a few pcs, printed, plus a handful of
// expressions. Memory reads come from the input itself, wrapped round.

#include "../../src/core/DebugVariables.h"
#include "../FuzzTarget.h"
#include "ElfQueries.h"

#include <cstring>
#include <span>
#include <string>

PEEKABOO_FUZZ_TARGET(elf_vars)
{
    using namespace adm::core;
    const std::span<const uint8_t> elf(data, size);
    DebugVariables vars;
    if (!vars.LoadFromElf(elf))
        return 0;

    VariableFrame frame;
    for (size_t r = 0; r < frame.regs.size(); ++r)
        frame.regs[r] = static_cast<uint32_t>(0x2000 + r * 0x10);
    frame.cfa = 0x3000;
    frame.readMemory = [&](uint32_t addr, uint8_t* out, size_t n) {
        if (size == 0 || n > 4096)
            return false;
        for (size_t i = 0; i < n; ++i)
            out[i] = data[(static_cast<size_t>(addr) + i) % size];
        return true;
    };

    size_t globals = 0;
    for (const auto& name : vars.GlobalNames()) {
        if (++globals > 32)
            break;
        (void)vars.Evaluate(name, frame);
        (void)vars.Evaluate("*" + name, frame, ValueFormat::Hex);
        (void)vars.Evaluate(name + "[1]", frame);
        (void)vars.Evaluate(name + ".x", frame);
        (void)vars.Evaluate("&" + name, frame);
    }

    size_t pcs = 0;
    for (const uint32_t pc : adm::fuzz::ElfQueryAddresses(elf)) {
        if (++pcs > 24)
            break;
        frame.linkPc = pc;
        (void)vars.FunctionAt(pc);
        size_t n = 0;
        for (const auto& local : vars.LocalsAt(pc)) {
            if (++n > 32)
                break;
            (void)vars.Evaluate(local.name, frame);
            (void)vars.Evaluate(local.name + "->next", frame, ValueFormat::Decimal);
        }
    }
    return 0;
}
