#include "HunkDebugInfo.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string_view>
#include <tuple>

#include <fmt/format.h>

#include "DebugLines.h"
#include "DebugSymbols.h"
#include "ElfHunkMap.h"

namespace adm::core {

namespace {

constexpr uint32_t HUNK_NAME = 0x3E8;
constexpr uint32_t HUNK_CODE = 0x3E9;
constexpr uint32_t HUNK_DATA = 0x3EA;
constexpr uint32_t HUNK_BSS = 0x3EB;
constexpr uint32_t HUNK_RELOC32 = 0x3EC;
constexpr uint32_t HUNK_RELOC16 = 0x3ED;
constexpr uint32_t HUNK_RELOC8 = 0x3EE;
constexpr uint32_t HUNK_SYMBOL = 0x3F0;
constexpr uint32_t HUNK_DEBUG = 0x3F1;
constexpr uint32_t HUNK_END = 0x3F2;
constexpr uint32_t HUNK_HEADER = 0x3F3;
constexpr uint32_t HUNK_OVERLAY = 0x3F5;
constexpr uint32_t HUNK_BREAK = 0x3F6;
constexpr uint32_t HUNK_DREL32 = 0x3F7; // in an executable, LoadSeg reads it as RELOC32SHORT
constexpr uint32_t HUNK_RELOC32SHORT = 0x3FC;
constexpr uint32_t kTypeMask = 0x3FFFFFFF;
constexpr uint32_t kHunkfChip = 1u << 30;
constexpr uint32_t kHunkfFast = 1u << 31;
constexpr uint32_t kLineTag = 0x4C494E45; // "LINE"
constexpr uint32_t kZmagic = 0x10B;       // a GNU stabs block

// a.out symbol types: the stabs ones (any of the top three bits set) and the plain ones.
constexpr uint8_t N_STAB = 0xE0;
constexpr uint8_t N_TYPE = 0x1E;
constexpr uint8_t N_TEXT = 0x04;
constexpr uint8_t N_DATA = 0x06;
constexpr uint8_t N_BSS = 0x08;
constexpr uint8_t N_FUN = 0x24;
constexpr uint8_t N_STSYM = 0x26;
constexpr uint8_t N_LCSYM = 0x28;
constexpr uint8_t N_SLINE = 0x44;
constexpr uint8_t N_SO = 0x64;
constexpr uint8_t N_SOL = 0x84;
constexpr size_t kNlistSize = 12;

class Reader
{
public:
    explicit Reader(std::span<const uint8_t> d) : m_d(d) {}
    bool ok = true;
    bool AtEnd() const { return m_pos >= m_d.size(); }
    size_t Remaining() const { return m_d.size() - m_pos; }
    uint32_t Long()
    {
        if (m_pos + 4 > m_d.size()) {
            ok = false;
            m_pos = m_d.size();
            return 0;
        }
        const uint8_t* p = m_d.data() + m_pos;
        m_pos += 4;
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    }
    uint32_t Word()
    {
        if (m_pos + 2 > m_d.size()) {
            ok = false;
            m_pos = m_d.size();
            return 0;
        }
        const uint8_t* p = m_d.data() + m_pos;
        m_pos += 2;
        return (uint32_t(p[0]) << 8) | p[1];
    }
    bool Skip(uint64_t n)
    {
        if (m_pos + n > m_d.size()) {
            ok = false;
            m_pos = m_d.size();
            return false;
        }
        m_pos += static_cast<size_t>(n);
        return true;
    }
    std::span<const uint8_t> Bytes(uint64_t n)
    {
        if (m_pos + n > m_d.size()) {
            ok = false;
            m_pos = m_d.size();
            return {};
        }
        auto s = m_d.subspan(m_pos, static_cast<size_t>(n));
        m_pos += static_cast<size_t>(n);
        return s;
    }
    std::string String(uint32_t longs)
    {
        const uint64_t n = uint64_t(longs) * 4;
        if (m_pos + n > m_d.size()) {
            ok = false;
            m_pos = m_d.size();
            return {};
        }
        std::string s(reinterpret_cast<const char*>(m_d.data() + m_pos), static_cast<size_t>(n));
        m_pos += static_cast<size_t>(n);
        s.erase(std::find(s.begin(), s.end(), '\0'), s.end());
        return s;
    }

private:
    std::span<const uint8_t> m_d;
    size_t m_pos = 0;
};

uint32_t Be32(const uint8_t* p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

std::string JoinStabPath(const std::string& dir, std::string_view name)
{
    const bool absolute =
        !name.empty() && (name[0] == '/' || name[0] == '\\' || (name.size() > 1 && name[1] == ':'));
    if (absolute || dir.empty())
        return std::string(name);
    std::string p = dir;
    if (p.back() != '/' && p.back() != '\\')
        p += '/';
    return p + std::string(name);
}

// The name part of a stabs string: "main:F(0,1)" -> "main".
std::string_view StabName(std::string_view s)
{
    const size_t colon = s.find(':');
    return colon == std::string_view::npos ? s : s.substr(0, colon);
}

struct Nlist
{
    uint32_t strx;
    uint8_t type;
    uint16_t desc;
    uint32_t value;
};

// Where a link address falls: the hunk whose end-to-end range holds it.
int HunkAt(const HunkDebugInfo& info, uint32_t addr, bool codeOnly)
{
    for (const auto& s : info.sections)
        if (addr >= s.linkAddr && addr - s.linkAddr < s.size && (!codeOnly || s.kind == "code"))
            return s.index;
    return -1;
}

// The body of a stabs block, after ZMAGIC and the symbol table's size: see ReadHunkDebugInfo.
void ParseStabs(std::span<const uint8_t> body, uint32_t symSize, HunkDebugInfo& out)
{
    if (body.size() < 4 || symSize > body.size() - 4) {
        ++out.otherDebugBlocks;
        return;
    }
    const uint32_t strSize = Be32(body.data());
    const auto entries = body.subspan(4, symSize);
    const auto strtab =
        body.subspan(4 + symSize, std::min<size_t>(strSize, body.size() - 4 - symSize));
    ++out.stabsBlocks;

    std::vector<Nlist> syms;
    syms.reserve(entries.size() / kNlistSize);
    for (size_t i = 0; i + kNlistSize <= entries.size(); i += kNlistSize) {
        const uint8_t* e = entries.data() + i;
        syms.push_back({Be32(e), e[4], static_cast<uint16_t>((e[6] << 8) | e[7]), Be32(e + 8)});
    }

    // Concatenated .stabstr sections: each compilation unit's .stab starts with a header entry
    // (type 0, n_desc = its entry count, n_value = its strings' size) and its string offsets
    // count from where its strings start. A merged table (or the old whole-symtab block) has
    // offsets from the table's start. Headers whose sizes add up to the table are the first.
    uint64_t headerTotal = 0;
    size_t headers = 0;
    for (const auto& s : syms)
        if (s.type == 0 && s.desc > 0) {
            headerTotal += s.value;
            ++headers;
        }
    const bool perUnitStrings = headers >= 2 && headerTotal == strtab.size();

    uint64_t strBase = 0, nextStrBase = 0;
    auto str = [&](const Nlist& s) -> std::string_view {
        const uint64_t at = (perUnitStrings ? strBase : 0) + s.strx;
        if (s.strx == 0 || at >= strtab.size())
            return {};
        const char* p = reinterpret_cast<const char*>(strtab.data()) + at;
        const size_t room = strtab.size() - static_cast<size_t>(at);
        return {p, strnlen(p, room)};
    };

    struct RawLine
    {
        uint32_t value;
        uint32_t funcStart;
        bool inFunc;
        uint32_t line;
        std::string file;
    };
    std::vector<RawLine> raw;
    std::string dir, file;
    uint32_t funcStart = 0;
    bool inFunc = false;
    std::map<uint32_t, std::string> functions; // link address -> C name
    std::vector<std::pair<uint32_t, std::string>> labels;

    for (const auto& s : syms) {
        if (s.type == 0 && s.desc > 0 && perUnitStrings) {
            strBase = nextStrBase;
            nextStrBase = strBase + s.value;
        }
        if (s.type == 0) {
            dir.clear();
            file.clear();
            inFunc = false;
            continue;
        }
        if ((s.type & N_STAB) == 0) {
            // A plain symbol (the old block format carries the whole a.out symbol table).
            const uint8_t t = s.type & N_TYPE;
            const std::string_view name = str(s);
            if ((t == N_TEXT || t == N_DATA || t == N_BSS) && !name.empty() &&
                !(name.size() > 2 && name.substr(name.size() - 2) == ".o"))
                labels.emplace_back(s.value, std::string(name));
            continue;
        }
        switch (s.type) {
            case N_SO: {
                const std::string_view name = str(s);
                if (name.empty()) { // the end of a compilation unit
                    dir.clear();
                    file.clear();
                    inFunc = false;
                } else if (name.back() == '/' || name.back() == '\\') {
                    dir = std::string(name);
                } else {
                    file = JoinStabPath(dir, name);
                }
                break;
            }
            case N_SOL:
                if (const std::string_view name = str(s); !name.empty())
                    file = JoinStabPath(dir, name);
                break;
            case N_FUN: {
                const std::string_view full = str(s);
                if (full.empty()) { // a function's end; the value is its size
                    inFunc = false;
                    break;
                }
                const size_t colon = full.find(':');
                const char kind = colon != std::string_view::npos && colon + 1 < full.size()
                                      ? full[colon + 1]
                                      : 0;
                if (kind == 'F' || kind == 'f') {
                    funcStart = s.value;
                    inFunc = true;
                    functions[s.value] = std::string(StabName(full));
                }
                break;
            }
            case N_STSYM:
            case N_LCSYM:
                if (const std::string_view name = StabName(str(s)); !name.empty())
                    labels.emplace_back(s.value, std::string(name));
                break;
            case N_SLINE:
                if (!file.empty() && s.desc != 0)
                    raw.push_back({s.value, funcStart, inFunc, s.desc, file});
                break;
            default:
                break;
        }
    }

    // gcc makes N_SLINE values relative to the function on some targets (ELF-style stabs).
    // Inside functions that do not start at 0, absolute values are never below the start and
    // relative ones nearly always are.
    size_t relative = 0, absolute = 0;
    for (const auto& l : raw)
        if (l.inFunc && l.funcStart > 0)
            ++(l.value < l.funcStart ? relative : absolute);
    const bool functionRelative = relative > absolute;

    std::map<std::pair<int, std::string>, size_t> blockOf;
    for (const auto& l : raw) {
        const uint32_t addr = functionRelative && l.inFunc ? l.funcStart + l.value : l.value;
        const int hunk = HunkAt(out, addr, true);
        if (hunk < 0)
            continue;
        auto [it, added] = blockOf.try_emplace({hunk, l.file}, out.lines.size());
        if (added) {
            HunkLineBlock b;
            b.hunk = hunk;
            b.file = l.file;
            out.lines.push_back(std::move(b));
        }
        out.lines[it->second].rows.emplace_back(addr - out.sections[hunk].linkAddr, l.line);
    }

    for (const auto& [addr, name] : functions)
        labels.emplace_back(addr, name);
    // A linker "_main" (plain or HUNK_SYMBOL, read before this block) where the stabs name the
    // function "main" keeps only the C name; a label already read is not added twice.
    auto shadowed = [&](int hunk, uint32_t offset, const std::string& name) {
        if (name.size() < 2 || name[0] != '_')
            return false;
        auto f = functions.find(out.sections[hunk].linkAddr + offset);
        return f != functions.end() && f->second == std::string_view(name).substr(1);
    };
    std::erase_if(out.symbols, [&](const HunkSymbolDef& d) {
        return d.hunk >= 0 && static_cast<size_t>(d.hunk) < out.sections.size() &&
               shadowed(d.hunk, d.offset, d.name);
    });
    std::set<std::tuple<int, uint32_t, std::string>> have;
    for (const auto& d : out.symbols)
        have.emplace(d.hunk, d.offset, d.name);
    for (const auto& [addr, name] : labels) {
        const int hunk = HunkAt(out, addr, false);
        if (hunk < 0)
            continue;
        const uint32_t offset = addr - out.sections[hunk].linkAddr;
        if (shadowed(hunk, offset, name) || !have.emplace(hunk, offset, name).second)
            continue;
        out.symbols.push_back({hunk, offset, name});
    }
}

void ReadDebugBlock(Reader& r, int hunk, HunkDebugInfo& out)
{
    const uint32_t longs = r.Long();
    if (longs < 3) {
        r.Skip(uint64_t(longs) * 4);
        ++out.otherDebugBlocks;
        return;
    }
    const uint32_t base = r.Long();
    const uint32_t tag = r.Long();
    if (tag != kLineTag && base == kZmagic) {
        // A stabs block: `tag` is the symbol table's size.
        ParseStabs(r.Bytes(uint64_t(longs - 2) * 4), tag, out);
        return;
    }
    if (tag != kLineTag) {
        r.Skip(uint64_t(longs - 2) * 4);
        ++out.otherDebugBlocks;
        return;
    }
    const uint32_t nameLongs = r.Long();
    if (uint64_t(nameLongs) + 3 > longs) {
        r.ok = false;
        return;
    }
    HunkLineBlock block;
    block.hunk = hunk;
    block.file = r.String(nameLongs);
    const uint32_t pairs = (longs - 3 - nameLongs) / 2;
    // The block's length is the file's word, not a promise: reserve no more rows than the bytes
    // left could hold (a damaged length asked for 4 GB).
    block.rows.reserve(std::min<size_t>(pairs, r.Remaining() / 8));
    for (uint32_t i = 0; i < pairs && r.ok; ++i) {
        // SAS/C keeps flags in the top byte of the line number.
        const uint32_t line = r.Long() & 0x00FFFFFF;
        const uint32_t offset = r.Long();
        block.rows.emplace_back(base + offset, line);
    }
    if ((longs - 3 - nameLongs) & 1)
        r.Long(); // an odd trailing long
    if (!block.rows.empty())
        out.lines.push_back(std::move(block));
}

} // namespace

bool ReadHunkDebugInfo(std::span<const uint8_t> file, HunkDebugInfo& out, std::string& error)
{
    out = {};
    Reader r(file);
    if (r.Long() != HUNK_HEADER) {
        error = "not a hunk executable (no HUNK_HEADER)";
        return false;
    }
    for (uint32_t n = r.Long(); r.ok && n != 0; n = r.Long())
        r.Skip(uint64_t(n) * 4); // resident library names
    r.Long();                    // table size
    const uint32_t first = r.Long();
    const uint32_t last = r.Long();
    if (!r.ok || last < first || last - first > 4096) {
        error = "malformed HUNK_HEADER";
        return false;
    }
    const uint32_t count = last - first + 1;
    uint32_t link = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t v = r.Long();
        if ((v & (kHunkfChip | kHunkfFast)) == (kHunkfChip | kHunkfFast))
            r.Long(); // extended memory attributes
        HunkDebugSection s;
        s.index = static_cast<int>(i);
        s.size = (v & kTypeMask) * 4u;
        s.chip = (v & kHunkfChip) && !(v & kHunkfFast);
        s.linkAddr = link;
        link += s.size;
        out.sections.push_back(s);
    }
    if (!r.ok) {
        error = "truncated HUNK_HEADER";
        return false;
    }

    for (uint32_t h = 0; h < count; ++h) {
        HunkDebugSection& sec = out.sections[h];
        bool ended = false;
        while (!ended) {
            if (r.AtEnd()) {
                if (h + 1 == count)
                    return true; // the last hunk may run into the end of the file
                error = fmt::format("file ends before hunk {} is complete", h);
                return false;
            }
            const uint32_t type = r.Long() & kTypeMask;
            switch (type) {
                case HUNK_NAME:
                    r.Skip(uint64_t(r.Long()) * 4);
                    break;
                case HUNK_CODE:
                case HUNK_DATA:
                    r.Skip(uint64_t(r.Long() & kTypeMask) * 4);
                    sec.kind = type == HUNK_CODE ? "code" : "data";
                    break;
                case HUNK_BSS:
                    r.Long();
                    sec.kind = "bss";
                    break;
                case HUNK_RELOC32:
                case HUNK_RELOC16:
                case HUNK_RELOC8:
                    for (uint32_t n = r.Long(); r.ok && n != 0; n = r.Long())
                        r.Skip((uint64_t(n) + 1) * 4); // the target hunk, then the offsets
                    break;
                case HUNK_RELOC32SHORT:
                case HUNK_DREL32: {
                    uint64_t words = 0;
                    for (uint32_t n = r.Word(); r.ok; n = r.Word()) {
                        ++words;
                        if (n == 0)
                            break;
                        r.Skip((uint64_t(n) + 1) * 2);
                        words += n + 1;
                    }
                    if (words & 1)
                        r.Word(); // padded to a longword
                    break;
                }
                case HUNK_SYMBOL:
                    for (uint32_t n = r.Long(); r.ok && n != 0; n = r.Long()) {
                        HunkSymbolDef sym;
                        sym.hunk = static_cast<int>(h);
                        sym.name = r.String(n & 0x00FFFFFF);
                        sym.offset = r.Long();
                        if (!sym.name.empty())
                            out.symbols.push_back(std::move(sym));
                    }
                    break;
                case HUNK_DEBUG:
                    ReadDebugBlock(r, static_cast<int>(h), out);
                    break;
                case HUNK_END:
                    ended = true;
                    break;
                case HUNK_OVERLAY:
                case HUNK_BREAK:
                    return true; // what follows is overlay nodes, never loaded with the root
                default:
                    error = fmt::format("cannot step over hunk block ${:X} in hunk {}", type, h);
                    return !out.lines.empty() || !out.symbols.empty();
            }
            if (!r.ok) {
                error = fmt::format("file ends inside hunk {}", h);
                return false;
            }
        }
        if (sec.kind.empty())
            sec.kind = "bss";
    }

    // GNU ld's amigaos back end writes its stabs block after the last hunk: a HUNK_DEBUG with a
    // HUNK_END of its own that HUNK_HEADER does not count. A block cut short costs only itself.
    while (!r.AtEnd()) {
        const uint32_t type = r.Long() & kTypeMask;
        if (type == HUNK_DEBUG)
            ReadDebugBlock(r, static_cast<int>(count) - 1, out);
        else if (type != HUNK_END)
            break;
        if (!r.ok)
            break;
    }
    return true;
}

bool BuildHunkDebugReaders(const HunkDebugInfo& info, DebugSymbols& symbols, DebugLines& lines,
                           std::vector<MappedSection>& sections)
{
    sections.clear();
    for (const auto& s : info.sections) {
        MappedSection m;
        m.name = fmt::format("hunk{}.{}", s.index, s.kind);
        m.linkAddr = s.linkAddr;
        m.size = s.size;
        m.chip = s.chip;
        m.bss = s.kind == "bss";
        m.hunkIndex = s.index;
        sections.push_back(std::move(m));
    }

    // One sequence a code hunk, every file's rows merged in address order: an include's rows
    // sit between the including file's, and separate sequences would overlap.
    lines.Clear();
    for (const auto& s : info.sections) {
        if (s.kind != "code")
            continue;
        std::vector<DebugLines::SequenceRow> rows;
        for (const auto& b : info.lines) {
            if (b.hunk != s.index)
                continue;
            const uint32_t fileId = lines.AddFile(b.file);
            for (const auto& [offset, line] : b.rows)
                if (offset < s.size)
                    rows.push_back({s.linkAddr + offset, line, fileId});
        }
        std::stable_sort(rows.begin(), rows.end(),
                         [](const auto& a, const auto& b) { return a.address < b.address; });
        lines.AddSequence(rows, s.linkAddr + s.size);
    }

    std::vector<ElfSymbol> labels;
    for (const auto& sym : info.symbols) {
        if (sym.hunk < 0 || static_cast<size_t>(sym.hunk) >= info.sections.size())
            continue;
        const HunkDebugSection& s = info.sections[sym.hunk];
        ElfSymbol e;
        e.address = s.linkAddr + sym.offset;
        e.name = sym.name;
        e.kind = ElfSymbol::Kind::Label;
        e.global = true;
        e.section = sections[sym.hunk].name;
        e.inCode = s.kind == "code";
        labels.push_back(std::move(e));
    }
    symbols.LoadLabels(std::move(labels));
    return lines.IsLoaded() || symbols.IsLoaded();
}

} // namespace adm::core
