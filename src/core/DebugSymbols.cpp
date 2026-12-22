#include "DebugSymbols.h"
#include "DwarfReader.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace adm::core {

namespace {

// --- Minimal ELF32 constants (see the System V ABI / elf.h) ---
constexpr uint32_t kShtSymtab = 2;
constexpr uint32_t kShtStrtab = 3;
constexpr int kSttNoType = 0; // st_info & 0xf
constexpr int kSttObject = 1;
constexpr int kSttFunc = 2;
constexpr uint16_t kShnUndef = 0;
constexpr uint16_t kShnLoReserve = 0xff00; // ABS, COMMON and the rest

constexpr uint32_t kShfExecInstr = 0x4;

// Elf32_Sym layout (16 bytes)
constexpr size_t kSymSize = 16;
constexpr size_t kStName = 0;
constexpr size_t kStValue = 4;
constexpr size_t kStSize = 8;
constexpr size_t kStInfo = 12;
constexpr size_t kStShndx = 14;

// Endian-aware fixed-width reads over a byte span. All ELF32 multi-byte fields
// are read according to the file's declared endianness.
class ElfReader
{
public:
    ElfReader(std::span<const uint8_t> data, bool bigEndian) : m_data(data), m_be(bigEndian) {}

    uint16_t U16(size_t off) const
    {
        return m_be ? static_cast<uint16_t>((m_data[off] << 8) | m_data[off + 1])
                    : static_cast<uint16_t>((m_data[off + 1] << 8) | m_data[off]);
    }

    uint32_t U32(size_t off) const
    {
        if (m_be) {
            return (static_cast<uint32_t>(m_data[off]) << 24) |
                   (static_cast<uint32_t>(m_data[off + 1]) << 16) |
                   (static_cast<uint32_t>(m_data[off + 2]) << 8) |
                   static_cast<uint32_t>(m_data[off + 3]);
        }
        return (static_cast<uint32_t>(m_data[off + 3]) << 24) |
               (static_cast<uint32_t>(m_data[off + 2]) << 16) |
               (static_cast<uint32_t>(m_data[off + 1]) << 8) | static_cast<uint32_t>(m_data[off]);
    }

private:
    std::span<const uint8_t> m_data;
    bool m_be;
};

// Read a NUL-terminated string from a string table, bounds-checked.
std::string ReadStr(std::span<const uint8_t> table, uint32_t nameOff)
{
    return nameOff < table.size() ? dwarf::StrAt(table, nameOff) : std::string();
}

} // namespace

bool DebugSymbols::LoadFromElf(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        Clear();
        return false;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
    if (!LoadFromElf(bytes)) {
        return false;
    }
    m_sourcePath = path;
    return true;
}

bool DebugSymbols::LoadFromElf(std::span<const uint8_t> data)
{
    Clear();

    // Either byte order: the symbol table is all this reads.
    std::vector<dwarf::ElfSection> sections;
    if (!dwarf::ReadElfSections(data, sections, /*anyByteOrder=*/true)) {
        return false; // not an ELF32 (Amiga m68k is 32-bit), or its section headers are damaged
    }
    ElfReader r(data, data[dwarf::kEiData] == dwarf::kElfData2Msb);

    // Locate the .symtab section and its linked .strtab.
    const dwarf::ElfSection* symtab = nullptr;
    for (const dwarf::ElfSection& sh : sections) {
        if (sh.type == kShtSymtab) {
            symtab = &sh;
            break;
        }
    }
    // Only honour the standard 16-byte entry size.
    if (!symtab || symtab->entsize != kSymSize) {
        return false;
    }
    if (symtab->offset == 0 || symtab->size == 0 || symtab->link >= sections.size()) {
        return false; // no symbol table
    }
    if (!symtab->inFile) {
        return false;
    }
    const size_t symOff = symtab->offset;
    const size_t symSize = symtab->size;

    // Resolve the linked string table.
    const dwarf::ElfSection& strtab = sections[symtab->link];
    if (strtab.type != kShtStrtab || !strtab.inFile) {
        return false;
    }

    // Section names, for the Symbols window. Best effort: a missing or broken section-name
    // table just leaves them empty.
    std::vector<std::string> sectionNames(sections.size());
    std::vector<bool> sectionIsCode(sections.size(), false);
    for (size_t i = 0; i < sections.size(); ++i) {
        sectionNames[i] = sections[i].name;
        sectionIsCode[i] = (sections[i].flags & kShfExecInstr) != 0;
    }

    // Walk the symbol table, keeping FUNC symbols with a non-empty name for the profiler, and
    // every named defined symbol for the Symbols window.
    const size_t count = symSize / kSymSize;
    m_functions.reserve(count / 4 + 1);
    for (size_t i = 0; i < count; ++i) {
        const size_t se = symOff + i * kSymSize;
        const uint8_t info = data[se + kStInfo];
        const int type = info & 0xf;
        if (type != kSttFunc && type != kSttObject && type != kSttNoType) {
            continue;
        }
        const uint32_t nameOff = r.U32(se + kStName);
        std::string name = ReadStr(strtab.bytes, nameOff);
        if (name.empty()) {
            continue;
        }
        const uint16_t shndx = r.U16(se + kStShndx);
        if (shndx != kShnUndef && shndx < kShnLoReserve && name.rfind(".L", 0) != 0) {
            ElfSymbol sym;
            sym.address = r.U32(se + kStValue);
            sym.size = r.U32(se + kStSize);
            sym.name = name;
            sym.kind = type == kSttFunc     ? ElfSymbol::Kind::Function
                       : type == kSttObject ? ElfSymbol::Kind::Object
                                            : ElfSymbol::Kind::Label;
            sym.global = (info >> 4) == 1 || (info >> 4) == 2;
            if (shndx < sectionNames.size()) {
                sym.section = sectionNames[shndx];
                sym.inCode = sectionIsCode[shndx];
            }
            m_all.push_back(std::move(sym));
        }
        if (type != kSttFunc) {
            continue;
        }
        FunctionSymbol fn;
        fn.address = r.U32(se + kStValue);
        fn.size = r.U32(se + kStSize);
        fn.name = std::move(name);
        m_functions.push_back(std::move(fn));
    }

    // Sort by address so ResolvePc can binary-search. Where two symbols share an
    // address, prefer the one with a declared size (more precise range).
    std::sort(m_functions.begin(), m_functions.end(),
              [](const FunctionSymbol& a, const FunctionSymbol& b) {
                  if (a.address != b.address) {
                      return a.address < b.address;
                  }
                  return a.size > b.size;
              });
    std::stable_sort(m_all.begin(), m_all.end(),
                     [](const ElfSymbol& a, const ElfSymbol& b) { return a.address < b.address; });

    // An assembler's ELF has labels and no functions; it still counts as loaded, so its line
    // info and its symbols reach the debugger.
    return !m_functions.empty() || !m_all.empty();
}

void DebugSymbols::LoadLabels(std::vector<ElfSymbol> labels)
{
    Clear();
    m_all = std::move(labels);
    std::stable_sort(m_all.begin(), m_all.end(),
                     [](const ElfSymbol& a, const ElfSymbol& b) { return a.address < b.address; });
}

void DebugSymbols::Clear()
{
    m_functions.clear();
    m_all.clear();
    m_sourcePath.clear();
}

const FunctionSymbol* DebugSymbols::ResolvePc(uint32_t linkAddr) const
{
    if (m_functions.empty()) {
        return nullptr;
    }
    // Find the last function whose start address is <= linkAddr.
    auto it =
        std::upper_bound(m_functions.begin(), m_functions.end(), linkAddr,
                         [](uint32_t addr, const FunctionSymbol& fn) { return addr < fn.address; });
    if (it == m_functions.begin()) {
        return nullptr; // before the first function
    }
    --it;
    if (it->size != 0) {
        if (linkAddr >= it->address + it->size) {
            return nullptr; // fell in a gap after a sized function
        }
    } else {
        // Unsized: treat as extending to the next function's start.
        auto next = it + 1;
        if (next != m_functions.end() && linkAddr >= next->address) {
            return nullptr;
        }
    }
    return &*it;
}

std::optional<std::string> DebugSymbols::FindSiblingElf(const std::string& executablePath)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path exe(executablePath);
    fs::path dir = exe.parent_path();
    if (dir.empty()) {
        dir = ".";
    }
    if (!fs::is_directory(dir, ec)) {
        return std::nullopt;
    }

    // 1) Same base name: a.exe -> a.elf.
    fs::path sameName = exe;
    sameName.replace_extension(".elf");
    if (fs::is_regular_file(sameName, ec)) {
        return sameName.string();
    }

    // 2) Fall back to a lone .elf in the directory.
    std::optional<std::string> onlyElf;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        fs::path p = entry.path();
        std::string ext = p.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".elf") {
            if (onlyElf) {
                return std::nullopt; // ambiguous: more than one .elf
            }
            onlyElf = p.string();
        }
    }
    return onlyElf;
}

bool DebugSymbols::LoadForExecutable(const std::string& executablePath)
{
    auto elf = FindSiblingElf(executablePath);
    if (!elf) {
        Clear();
        return false;
    }
    return LoadFromElf(*elf);
}

} // namespace adm::core
