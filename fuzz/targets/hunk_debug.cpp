// The debug info a hunk executable carries itself - HUNK_SYMBOL, HUNK_DEBUG LINE blocks, GNU
// stabs - and the line/symbol readers the source debugger builds from it, queried.

#include "../../src/core/DebugLines.h"
#include "../../src/core/DebugSymbols.h"
#include "../../src/core/ElfHunkMap.h"
#include "../../src/core/HunkDebugInfo.h"
#include "../FuzzTarget.h"

#include <span>
#include <string>
#include <vector>

PEEKABOO_FUZZ_TARGET(hunk_debug)
{
    using namespace adm::core;
    HunkDebugInfo info;
    std::string error;
    if (!ReadHunkDebugInfo(std::span<const uint8_t>(data, size), info, error))
        return 0;

    DebugSymbols symbols;
    DebugLines lines;
    std::vector<MappedSection> sections;
    if (!BuildHunkDebugReaders(info, symbols, lines, sections))
        return 0;
    for (const auto& block : info.lines) {
        for (const auto& [offset, line] : block.rows) {
            (void)lines.ResolveLine(offset);
            (void)symbols.ResolvePc(offset);
        }
        (void)lines.LinesWithCode(block.file);
        if (!block.rows.empty())
            (void)lines.ResolveLineToAddresses(block.file, block.rows.front().second);
    }
    return 0;
}
