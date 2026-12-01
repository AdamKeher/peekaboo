#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace adm::core {

/// One allocated section of an ELF, with its file bytes and which of them the loader rewrites.
///
/// For finding a program in the Amiga's memory when nothing recorded where it went - a disk whose
/// own loader flattens and relocates its programs has no LoadSeg and no seglist (todo.md, the
/// Sneezeman player). What the loader cannot change is every byte that is not a relocation site,
/// so those are what is searched for.
struct ElfSectionBytes
{
    std::string name;
    uint32_t linkAddr = 0;
    uint32_t size = 0;
    bool bss = false;  // SHT_NOBITS: nothing in the file, nothing to search for
    bool exec = false; // SHF_EXECINSTR
    std::vector<uint8_t> bytes;
    // 1 where a relocation writes the byte (any relocation type: a flattened program moves its
    // sections relative to each other, so even a PC-relative reference between them changes).
    std::vector<uint8_t> relocated;
};

/// Every SHF_ALLOC section, in section-header order, with its bytes and relocation mask (from the
/// .rela.* / .rel.* sections a `--emit-relocs` link leaves in). False with a reason on a bad file.
bool ReadElfSectionBytes(std::span<const uint8_t> elf, std::vector<ElfSectionBytes>& out,
                         std::string& outError);

/// A span of emulated memory to search.
struct MemorySpan
{
    uint32_t base = 0;
    const uint8_t* data = nullptr;
    uint32_t size = 0;
};

/// Where `section`'s first `windowBytes` bytes sit in `memory`, relocation sites ignored. At most
/// `maxHits` addresses. Empty when the window has fewer than 16 bytes the loader leaves alone -
/// there is nothing reliable to look for.
std::vector<uint32_t> FindSectionImage(const ElfSectionBytes& section,
                                       const std::vector<MemorySpan>& memory,
                                       size_t windowBytes = 256, size_t maxHits = 4);

} // namespace adm::core
