#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "SegListResolver.h" // AmigaSegment

namespace adm::core {

struct Annotation;
struct SourceDebugContext;

/**
 * @brief One symbol of the program being debugged, wherever it came from.
 *
 * A row of the Symbols window, of the console's SYM and of the MCP list_symbols tool. Three
 * sources feed it: the sibling ELF's symbol table (every kind, not just the functions the
 * profiler uses), the HUNK_SYMBOL blocks of a plain hunk executable (what vasm and Devpac
 * keep), and the labels the user has put on addresses in the Annotations window.
 */
struct ProgramSymbol
{
    enum class Kind : uint8_t {
        Function,
        Data,
        Label,
        UserLabel,
    };
    enum class Source : uint8_t {
        Elf,
        Hunk,
        Annotation,
    };
    std::string name;
    // Where it is in this run. nullopt while the program has not been found in memory (not
    // started yet, or its seglist could not be walked).
    std::optional<uint32_t> address;
    uint32_t link = 0; // ELF link-time address, offset into its hunk, or a label's address
    uint32_t size = 0; // 0 = unknown
    Kind kind = Kind::Label;
    Source source = Source::Elf;
    bool global = false;
    std::string section; // ".text", "hunk 1 DATA", or empty
};

const char* SymbolKindName(ProgramSymbol::Kind kind);

/**
 * @brief The HUNK_SYMBOL entries of one executable, and where its hunks are in this run.
 */
struct HunkSymbolSet
{
    struct Entry
    {
        int hunk = 0;
        uint32_t offset = 0;
        std::string name;
    };
    std::string path;
    std::vector<Entry> entries;
    std::vector<std::string> hunkKinds; // "CODE" / "DATA" / "BSS", by hunk index
    // The running process's seglist, one segment per hunk. Empty = not placed.
    std::vector<AmigaSegment> segments;

    [[nodiscard]] bool Empty() const { return entries.empty(); }
    [[nodiscard]] bool Placed() const { return !segments.empty(); }

    // False with `error` set when the bytes are not a hunk executable or carry no symbols.
    static bool FromExecutable(const std::vector<uint8_t>& bytes, HunkSymbolSet& out,
                               std::string& error);
};

/**
 * @brief Every symbol the three sources know, sorted by address; unplaced ones last, by name.
 * Any source may be null.
 */
std::vector<ProgramSymbol> CollectProgramSymbols(const SourceDebugContext* elf,
                                                 const HunkSymbolSet* hunks,
                                                 const std::map<uint32_t, Annotation>* labels);

struct SymbolFilter
{
    std::string text; // case-insensitive substring of the name; empty = all
    bool functions = true;
    bool data = true;
    bool labels = true;
    bool userLabels = true;

    [[nodiscard]] bool Matches(const ProgramSymbol& sym) const;
};

// An exact name: case-sensitive first, then case-insensitive. Placed symbols win.
const ProgramSymbol* FindSymbolByName(const std::vector<ProgramSymbol>& symbols,
                                      const std::string& name);

// The symbol an address belongs to: a sized symbol that covers it, else the nearest placed
// symbol before it within 64 KB. `offset` is the distance from its start.
const ProgramSymbol* FindSymbolForAddress(const std::vector<ProgramSymbol>& symbols, uint32_t addr,
                                          uint32_t& offset);

} // namespace adm::core
