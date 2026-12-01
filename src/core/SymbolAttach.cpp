#include "SymbolAttach.h"

#include <algorithm>

namespace adm::core {

namespace {

constexpr uint32_t kShfAlloc = 0x2;
constexpr uint32_t kShfExecInstr = 0x4;
constexpr uint32_t kShtRela = 4;
constexpr uint32_t kShtNobits = 8;
constexpr uint32_t kShtRel = 9;
constexpr uint16_t kEtExec = 2;

struct Reader
{
    std::span<const uint8_t> d;
    bool big = true;

    bool Ok(size_t off, size_t len) const { return off <= d.size() && len <= d.size() - off; }
    uint16_t U16(size_t off) const
    {
        if (!Ok(off, 2))
            return 0;
        return big ? static_cast<uint16_t>((d[off] << 8) | d[off + 1])
                   : static_cast<uint16_t>((d[off + 1] << 8) | d[off]);
    }
    uint32_t U32(size_t off) const
    {
        if (!Ok(off, 4))
            return 0;
        return big ? (static_cast<uint32_t>(d[off]) << 24) |
                         (static_cast<uint32_t>(d[off + 1]) << 16) |
                         (static_cast<uint32_t>(d[off + 2]) << 8) | d[off + 3]
                   : (static_cast<uint32_t>(d[off + 3]) << 24) |
                         (static_cast<uint32_t>(d[off + 2]) << 16) |
                         (static_cast<uint32_t>(d[off + 1]) << 8) | d[off];
    }
};

// Bytes an m68k relocation writes, by type (R_68K_32/16/8 and the PC-relative ones). Anything
// else is masked as a long, which can only make the search more cautious.
uint32_t RelocWidth(uint32_t type)
{
    switch (type) {
        case 2: // R_68K_16
        case 5: // R_68K_PC16
            return 2;
        case 3: // R_68K_8
        case 6: // R_68K_PC8
            return 1;
        default:
            return 4;
    }
}

} // namespace

bool ReadElfSectionBytes(std::span<const uint8_t> elf, std::vector<ElfSectionBytes>& out,
                         std::string& outError)
{
    out.clear();
    if (elf.size() < 52 || elf[0] != 0x7F || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F') {
        outError = "not an ELF file";
        return false;
    }
    if (elf[4] != 1) {
        outError = "only 32-bit ELF is supported";
        return false;
    }
    const Reader r{elf, elf[5] == 2};
    const bool executable = r.U16(0x10) == kEtExec;
    const uint32_t shoff = r.U32(0x20);
    const uint16_t shentsize = r.U16(0x2E);
    const uint16_t shnum = r.U16(0x30);
    const uint16_t shstrndx = r.U16(0x32);
    if (shoff == 0 || shnum == 0 || shentsize < 40 || !r.Ok(shoff, size_t{shnum} * shentsize)) {
        outError = "ELF has no section headers";
        return false;
    }
    auto header = [&](uint16_t i) { return shoff + static_cast<size_t>(i) * shentsize; };
    const uint32_t shstrOff = r.U32(header(shstrndx) + 0x10);

    // Section index -> position in `out`, for the relocation pass.
    std::vector<int> slot(shnum, -1);
    for (uint16_t i = 0; i < shnum; ++i) {
        const size_t h = header(i);
        const uint32_t type = r.U32(h + 0x04);
        const uint32_t flags = r.U32(h + 0x08);
        const uint32_t size = r.U32(h + 0x14);
        if (!(flags & kShfAlloc) || size == 0)
            continue;
        ElfSectionBytes s;
        for (size_t p = shstrOff + r.U32(h + 0x00); p < elf.size() && elf[p] != 0; ++p)
            s.name.push_back(static_cast<char>(elf[p]));
        s.linkAddr = r.U32(h + 0x0C);
        s.size = size;
        s.bss = type == kShtNobits;
        s.exec = (flags & kShfExecInstr) != 0;
        if (!s.bss) {
            const uint32_t off = r.U32(h + 0x10);
            if (!r.Ok(off, size)) {
                outError = "section " + s.name + " runs past the end of the file";
                return false;
            }
            s.bytes.assign(elf.begin() + off, elf.begin() + off + size);
            s.relocated.assign(size, 0);
        }
        slot[i] = static_cast<int>(out.size());
        out.push_back(std::move(s));
    }
    if (out.empty()) {
        outError = "ELF has no allocated sections";
        return false;
    }

    // Relocation sections: sh_info names the section they patch.
    for (uint16_t i = 0; i < shnum; ++i) {
        const size_t h = header(i);
        const uint32_t type = r.U32(h + 0x04);
        if (type != kShtRela && type != kShtRel)
            continue;
        const uint32_t target = r.U32(h + 0x1C);
        if (target >= shnum || slot[target] < 0)
            continue;
        ElfSectionBytes& s = out[static_cast<size_t>(slot[target])];
        if (s.bss)
            continue;
        const uint32_t off = r.U32(h + 0x10);
        const uint32_t size = r.U32(h + 0x14);
        const uint32_t entsize = r.U32(h + 0x24) ? r.U32(h + 0x24) : (type == kShtRela ? 12 : 8);
        if (!r.Ok(off, size) || entsize < 8)
            continue;
        for (uint32_t e = 0; e + entsize <= size; e += entsize) {
            const uint32_t rOffset = r.U32(off + e);
            const uint32_t rType = r.U32(off + e + 4) & 0xFF;
            // An executable's r_offset is an address; a relocatable object's is section-relative.
            const uint32_t at = executable ? rOffset - s.linkAddr : rOffset;
            const uint32_t width = RelocWidth(rType);
            for (uint32_t b = 0; b < width; ++b)
                if (at + b < s.relocated.size())
                    s.relocated[at + b] = 1;
        }
    }
    return true;
}

std::vector<uint32_t> FindSectionImage(const ElfSectionBytes& section,
                                       const std::vector<MemorySpan>& memory, size_t windowBytes,
                                       size_t maxHits)
{
    std::vector<uint32_t> hits;
    if (section.bss || section.bytes.empty())
        return hits;
    const size_t window = std::min(windowBytes, section.bytes.size());
    size_t fixed = 0;
    for (size_t i = 0; i < window; ++i)
        fixed += section.relocated[i] == 0;
    if (fixed < 16)
        return hits;

    // Anchor on the first byte the loader leaves alone, then check the whole window.
    size_t anchor = 0;
    while (section.relocated[anchor])
        ++anchor;
    const uint8_t first = section.bytes[anchor];
    for (const MemorySpan& m : memory) {
        if (!m.data || m.size < window)
            continue;
        for (uint32_t start = 0; start + window <= m.size; start += 2) { // code and data are even
            if (m.data[start + anchor] != first)
                continue;
            bool match = true;
            for (size_t i = 0; i < window && match; ++i)
                match = section.relocated[i] || m.data[start + i] == section.bytes[i];
            if (!match)
                continue;
            hits.push_back(m.base + start);
            if (hits.size() >= maxHits)
                return hits;
        }
    }
    return hits;
}

} // namespace adm::core
