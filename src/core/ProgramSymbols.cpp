#include "ProgramSymbols.h"

#include <algorithm>
#include <cctype>

#include "DebugSymbols.h"
#include "ElfHunkMap.h"
#include "HunkParser.h"
#include "MemoryAnnotations.h"
#include "SourceDebugContext.h"

namespace adm::core {

namespace {

std::string Lower(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool EqualsNoCase(const std::string& a, const std::string& b)
{
    return a.size() == b.size() && Lower(a) == Lower(b);
}

} // namespace

const char* SymbolKindName(ProgramSymbol::Kind kind)
{
    switch (kind) {
        case ProgramSymbol::Kind::Function:
            return "function";
        case ProgramSymbol::Kind::Data:
            return "data";
        case ProgramSymbol::Kind::Label:
            return "label";
        case ProgramSymbol::Kind::UserLabel:
            return "user label";
    }
    return "?";
}

bool HunkSymbolSet::FromExecutable(const std::vector<uint8_t>& bytes, HunkSymbolSet& out,
                                   std::string& error)
{
    const HunkParseResult parsed = HunkParser::Parse(bytes);
    if (!parsed.success) {
        error = parsed.errorMessage.empty() ? "not a hunk executable" : parsed.errorMessage;
        return false;
    }
    if (parsed.executableType != ExecutableType::Executable) {
        error = "not a hunk executable (" + parsed.executableTypeName + ")";
        return false;
    }
    HunkSymbolSet set;
    // One kind per hunk the file holds, counted from the hunks parsed rather than taken from the
    // header's load range, so the table is bounded by the file itself.
    size_t hunkCount = 0;
    for (const auto& h : parsed.hunks)
        if (h.index >= 0 &&
            (h.type == HunkType::Code || h.type == HunkType::Data || h.type == HunkType::BSS))
            hunkCount = std::max(hunkCount, static_cast<size_t>(h.index) + 1);
    set.hunkKinds.assign(hunkCount, std::string{});
    for (const auto& h : parsed.hunks) {
        if (h.index < 0 || static_cast<size_t>(h.index) >= hunkCount)
            continue;
        if (h.type == HunkType::Code)
            set.hunkKinds[static_cast<size_t>(h.index)] = "CODE";
        else if (h.type == HunkType::Data)
            set.hunkKinds[static_cast<size_t>(h.index)] = "DATA";
        else if (h.type == HunkType::BSS)
            set.hunkKinds[static_cast<size_t>(h.index)] = "BSS";
        for (size_t i = 0; i < h.symbols.size() && i < h.symbolValues.size(); ++i)
            if (!h.symbols[i].empty())
                set.entries.push_back({h.index, h.symbolValues[i], h.symbols[i]});
    }
    if (set.entries.empty()) {
        error = "the executable has no HUNK_SYMBOL entries (assembled without symbols?)";
        return false;
    }
    out = std::move(set);
    return true;
}

std::vector<ProgramSymbol> CollectProgramSymbols(const SourceDebugContext* elf,
                                                 const HunkSymbolSet* hunks,
                                                 const std::map<uint32_t, Annotation>* labels)
{
    std::vector<ProgramSymbol> out;
    if (elf && elf->symbols) {
        for (const auto& s : elf->symbols->AllSymbols()) {
            ProgramSymbol p;
            p.name = s.name;
            p.link = s.address;
            p.size = s.size;
            // By the symbol's own section when the hunk map has placed it: an assembler's ELF
            // starts every section at link address 0, so the address alone cannot say whether
            // $2C is in the code or in the chip data.
            p.address = std::nullopt;
            if (elf->hunkMap && elf->hunkMap->IsRelocated() && !s.section.empty()) {
                for (const auto& sec : elf->hunkMap->Sections()) {
                    if (sec.relocated && sec.name == s.section && s.address >= sec.linkAddr &&
                        s.address - sec.linkAddr <= sec.size) {
                        p.address = sec.runtimeBase + (s.address - sec.linkAddr);
                        break;
                    }
                }
            }
            if (!p.address)
                p.address = elf->ToRuntime(s.address);
            // A plain label outside the code is data, as a HUNK_SYMBOL in a DATA hunk is.
            p.kind = s.kind == ElfSymbol::Kind::Function ? ProgramSymbol::Kind::Function
                     : s.kind == ElfSymbol::Kind::Object ? ProgramSymbol::Kind::Data
                     : s.inCode                          ? ProgramSymbol::Kind::Label
                                                         : ProgramSymbol::Kind::Data;
            p.source = ProgramSymbol::Source::Elf;
            p.global = s.global;
            p.section = s.section;
            out.push_back(std::move(p));
        }
    }
    if (hunks) {
        for (const auto& e : hunks->entries) {
            ProgramSymbol p;
            p.name = e.name;
            p.link = e.offset;
            const std::string kind =
                e.hunk >= 0 && e.hunk < static_cast<int>(hunks->hunkKinds.size())
                    ? hunks->hunkKinds[static_cast<size_t>(e.hunk)]
                    : std::string{};
            p.kind = kind == "CODE" ? ProgramSymbol::Kind::Label : ProgramSymbol::Kind::Data;
            p.source = ProgramSymbol::Source::Hunk;
            p.section = "hunk " + std::to_string(e.hunk) + (kind.empty() ? "" : " " + kind);
            if (e.hunk >= 0 && e.hunk < static_cast<int>(hunks->segments.size())) {
                const AmigaSegment& seg = hunks->segments[static_cast<size_t>(e.hunk)];
                // An offset past the segment means the seglist is not this executable's.
                if (seg.size == 0 || e.offset <= seg.size)
                    p.address = seg.base + e.offset;
            }
            out.push_back(std::move(p));
        }
    }
    if (labels) {
        for (const auto& [addr, note] : *labels) {
            if (note.label.empty())
                continue;
            ProgramSymbol p;
            p.name = note.label;
            p.link = addr;
            p.address = addr;
            p.kind = ProgramSymbol::Kind::UserLabel;
            p.source = ProgramSymbol::Source::Annotation;
            out.push_back(std::move(p));
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const ProgramSymbol& a, const ProgramSymbol& b) {
        if (a.address.has_value() != b.address.has_value())
            return a.address.has_value();
        if (a.address && *a.address != *b.address)
            return *a.address < *b.address;
        if (!a.address)
            return a.name < b.name;
        return false;
    });
    return out;
}

bool SymbolFilter::Matches(const ProgramSymbol& sym) const
{
    switch (sym.kind) {
        case ProgramSymbol::Kind::Function:
            if (!functions)
                return false;
            break;
        case ProgramSymbol::Kind::Data:
            if (!data)
                return false;
            break;
        case ProgramSymbol::Kind::Label:
            if (!labels)
                return false;
            break;
        case ProgramSymbol::Kind::UserLabel:
            if (!userLabels)
                return false;
            break;
    }
    if (text.empty())
        return true;
    return Lower(sym.name).find(Lower(text)) != std::string::npos;
}

const ProgramSymbol* FindSymbolByName(const std::vector<ProgramSymbol>& symbols,
                                      const std::string& name)
{
    const ProgramSymbol* best = nullptr;
    for (int pass = 0; pass < 2 && !best; ++pass) {
        for (const auto& s : symbols) {
            const bool match = pass == 0 ? s.name == name : EqualsNoCase(s.name, name);
            if (!match)
                continue;
            if (s.address)
                return &s;
            if (!best)
                best = &s;
        }
    }
    return best;
}

const ProgramSymbol* FindSymbolForAddress(const std::vector<ProgramSymbol>& symbols, uint32_t addr,
                                          uint32_t& offset)
{
    constexpr uint32_t kMaxDistance = 0x10000;
    const ProgramSymbol* sized = nullptr;
    const ProgramSymbol* nearest = nullptr;
    for (const auto& s : symbols) {
        if (!s.address || *s.address > addr)
            continue;
        const uint32_t d = addr - *s.address;
        if (s.size != 0 && d < s.size) {
            // The tightest sized symbol that covers it.
            if (!sized || s.size < sized->size)
                sized = &s;
        }
        if (d <= kMaxDistance && (!nearest || *s.address > *nearest->address))
            nearest = &s;
    }
    const ProgramSymbol* pick = sized ? sized : nearest;
    if (pick)
        offset = addr - *pick->address;
    return pick;
}

} // namespace adm::core
