#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace adm::core {

// Where a program's bytes go: its sections (ELF) or hunks, and the symbols in them, read from
// the file alone - nothing needs to run.
struct SizeSection
{
    std::string name; // ".text", "hunk 0"
    std::string kind; // "code", "data", "bss"
    uint32_t address = 0;
    uint32_t size = 0; // in memory (a BSS section or a hunk's BSS tail takes no file space)
};

struct SizeSymbol
{
    std::string name;
    std::string section;
    std::string file; // the source file of its first line, when the ELF has a line table
    uint32_t address = 0;
    uint32_t size = 0;
    bool estimated = false; // no size recorded: up to the next symbol or the section's end
};

struct SizeProfile
{
    std::string format; // "elf" or "hunk"
    std::vector<SizeSection> sections;
    // Largest first. Each section's bytes no symbol covers are a "(no symbol)" row, so the
    // rows of a section add up to its size.
    std::vector<SizeSymbol> symbols;
};

// An ELF32 (with its line table when there is one) or a hunk executable. nullopt with the
// reason in `error` for anything else.
std::optional<SizeProfile> BuildSizeProfile(const std::vector<uint8_t>& bytes, std::string& error);

// Totals by kind, sections, source files (ELF with lines) and the `limit` largest symbols.
nlohmann::json SizeProfileToJson(const SizeProfile& profile, size_t limit);

// A speedscope sampled profile weighted in bytes: section > file > symbol, so its flame view
// is a map of the program's size.
std::string SizeProfileSpeedscope(const SizeProfile& profile, const std::string& name);

} // namespace adm::core
