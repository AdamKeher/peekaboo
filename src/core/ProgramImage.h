#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace adm::core {

/**
 * @brief A program file laid out for loading at a fixed address, without AmigaDOS.
 *
 * load_binary writes a freshly built program straight into a restored machine instead of
 * booting the disk it would normally come from. A raw binary (assembled with ORG at the load
 * address, or linked absolute) goes in byte for byte. A hunk executable cannot: its hunks
 * have to be placed and its HUNK_RELOC32 sites patched, which is LoadSeg()'s job when the OS
 * loads it. This does that job against a flat address range - the hunks back to back from
 * the base, each on an 8-byte boundary as AllocMem would give it, BSS zeroed - so the result
 * is one block of bytes to write and an entry point (the first hunk) to jump to.
 *
 * What is not supported is refused with a reason rather than loaded wrongly: overlays,
 * external references (object files), and the 16/8-bit and PC-relative relocation hunks.
 */
enum class ProgramFormat {
    Auto, // a hunk executable when the file starts with HUNK_HEADER ($000003F3), else raw
    Raw,
    Hunk,
};

struct ProgramSection
{
    int index = 0;
    std::string kind; // "code", "data", "bss" ("raw" for a raw binary)
    uint32_t addr = 0;
    uint32_t size = 0;     // bytes occupied, BSS included
    uint32_t fileSize = 0; // bytes that came from the file (0 for BSS)
    // Memory the hunk asked for: "any", "chip", "fast" (HUNKF_CHIP / HUNKF_FAST).
    std::string memory = "any";
};

struct ProgramImage
{
    bool hunk = false;
    uint32_t base = 0;
    uint32_t entry = 0;         // where execution starts: the first hunk, or the base
    std::vector<uint8_t> bytes; // what to write at `base`, gaps and BSS zero-filled
    std::vector<ProgramSection> sections;
    uint32_t relocations = 0; // HUNK_RELOC32 sites patched
    uint32_t End() const { return base + static_cast<uint32_t>(bytes.size()); }
};

// Lays `file` out for `base`. nullopt with `error` set when it cannot be loaded that way.
std::optional<ProgramImage> BuildProgramImage(const std::vector<uint8_t>& file, uint32_t base,
                                              ProgramFormat format, std::string& error);

} // namespace adm::core
