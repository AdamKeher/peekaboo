#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace adm::core {

class DebugLines;
class DebugSymbols;
struct MappedSection;

// One hunk of an executable, where its debug info puts it.
struct HunkDebugSection
{
    int index = 0;
    std::string kind;  // "code", "data" or "bss"
    uint32_t size = 0; // allocated bytes, from HUNK_HEADER
    bool chip = false;
    // Link address: the hunks laid end to end from 0, as an elf2hunk ELF's sections are, so
    // the code hunk's offsets are its link addresses and the "code hunk base" fallback holds.
    uint32_t linkAddr = 0;
};

// One source file's (offset, line) pairs for one hunk: a HUNK_DEBUG "LINE" block, or the
// N_SLINE rows of a stabs block that fall in that hunk.
struct HunkLineBlock
{
    int hunk = 0;
    std::string file;
    std::vector<std::pair<uint32_t, uint32_t>> rows; // (offset in the hunk, line), file order
};

struct HunkSymbolDef
{
    int hunk = 0;
    uint32_t offset = 0;
    std::string name;
};

struct HunkDebugInfo
{
    std::vector<HunkDebugSection> sections;
    std::vector<HunkSymbolDef> symbols;
    std::vector<HunkLineBlock> lines;
    size_t stabsBlocks = 0;      // GNU stabs blocks read (bebbo-gcc, GNU ld's amigaos back end)
    size_t otherDebugBlocks = 0; // HUNK_DEBUG blocks in neither LINE nor stabs format

    [[nodiscard]] bool HasLines() const { return !lines.empty(); }
};

/**
 * @brief Reads the debug info a hunk executable carries itself: HUNK_SYMBOL labels, HUNK_DEBUG
 *        "LINE" blocks (vasm -linedebug, vlink, SAS/C) and GNU stabs blocks (bebbo-gcc -g).
 *
 * The source-level debugger otherwise needs a sibling .elf, which an assembler program built
 * straight to a hunk executable does not have, nor a C program bebbo's toolchain linked.
 *
 * A stabs block is what GNU ld's amigaos back end writes: HUNK_DEBUG, its length, ZMAGIC
 * ($10B), the symbol table's and string table's sizes in bytes, the 12-byte a.out nlist
 * entries, then the strings, whose offsets count from the string table's start. It follows the
 * last hunk, with a HUNK_END of its own that HUNK_HEADER does not count. Its addresses are
 * link addresses, the hunks end to end from 0 (the amiga linker script's layout): N_SO / N_SOL
 * name the file, N_SLINE gives (address, line) - relative to the function's N_FUN when the
 * compiler made them so, which is told from the values - and N_FUN, N_STSYM and N_LCSYM add
 * labels for functions and static variables. Strings relative to each compilation unit's
 * header entry (concatenated .stabstr sections) are told from the headers' sizes.
 *
 * Everything else in the file is stepped over. False with `error` when the file is not a hunk
 * executable or is cut short.
 */
bool ReadHunkDebugInfo(std::span<const uint8_t> file, HunkDebugInfo& out, std::string& error);

/**
 * @brief The readers the debugger uses, at link addresses: the code hunks' LINE rows (data
 *        hunks' lines are left out: a dc.l never runs, and lcov would call it unexecuted), the
 *        labels, and one unplaced section per hunk for ElfHunkMap.
 *
 * Returns false when there is neither a line row nor a label.
 */
bool BuildHunkDebugReaders(const HunkDebugInfo& info, DebugSymbols& symbols, DebugLines& lines,
                           std::vector<MappedSection>& sections);

} // namespace adm::core
