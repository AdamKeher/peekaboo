#include "SizeProfile.h"

#include <algorithm>
#include <map>
#include <span>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "DebugLines.h"
#include "DebugSymbols.h"
#include "HunkParser.h"

namespace adm::core {

using json = nlohmann::json;

namespace {

constexpr const char* kNoSymbol = "(no symbol)";

struct ElfReader
{
    const std::vector<uint8_t>& d;
    bool be = true;

    uint32_t U32(size_t o) const
    {
        if (o + 4 > d.size())
            return 0;
        return be ? (static_cast<uint32_t>(d[o]) << 24) | (static_cast<uint32_t>(d[o + 1]) << 16) |
                        (static_cast<uint32_t>(d[o + 2]) << 8) | d[o + 3]
                  : (static_cast<uint32_t>(d[o + 3]) << 24) |
                        (static_cast<uint32_t>(d[o + 2]) << 16) |
                        (static_cast<uint32_t>(d[o + 1]) << 8) | d[o];
    }
    uint16_t U16(size_t o) const
    {
        if (o + 2 > d.size())
            return 0;
        return be ? static_cast<uint16_t>((d[o] << 8) | d[o + 1])
                  : static_cast<uint16_t>((d[o + 1] << 8) | d[o]);
    }
};

// The allocated sections of an ELF32: what the program occupies once loaded.
bool ElfSections(const std::vector<uint8_t>& d, std::vector<SizeSection>& out, std::string& error)
{
    if (d.size() < 52 || d[4] != 1) {
        error = "only 32-bit ELF files are read";
        return false;
    }
    ElfReader r{d, d[5] != 1};
    const uint32_t shoff = r.U32(0x20);
    const uint16_t shentsize = r.U16(0x2E);
    const uint16_t shnum = r.U16(0x30);
    const uint16_t shstrndx = r.U16(0x32);
    if (!shoff || shentsize < 40 || shstrndx >= shnum ||
        shoff + static_cast<size_t>(shnum) * shentsize > d.size()) {
        error = "the ELF's section headers do not fit the file";
        return false;
    }
    const size_t strtab = r.U32(shoff + static_cast<size_t>(shstrndx) * shentsize + 16);
    for (uint16_t i = 0; i < shnum; ++i) {
        const size_t h = shoff + static_cast<size_t>(i) * shentsize;
        const uint32_t type = r.U32(h + 4);
        const uint32_t flags = r.U32(h + 8);
        if (!(flags & 0x2) || type == 0) // SHF_ALLOC
            continue;
        SizeSection s;
        for (size_t p = strtab + r.U32(h); p < d.size() && d[p]; ++p)
            s.name.push_back(static_cast<char>(d[p]));
        s.address = r.U32(h + 12);
        s.size = r.U32(h + 20);
        s.kind = (flags & 0x4) ? "code" : type == 8 ? "bss" : "data"; // SHF_EXECINSTR, NOBITS
        if (s.size)
            out.push_back(std::move(s));
    }
    return true;
}

// Within one section: a symbol inside an earlier one's span is part of it; one without a
// size runs to the next symbol; what nothing covers is a "(no symbol)" row.
void Attribute(const SizeSection& sec, std::vector<SizeSymbol> syms, std::vector<SizeSymbol>& out)
{
    std::stable_sort(syms.begin(), syms.end(), [](const SizeSymbol& a, const SizeSymbol& b) {
        return a.address != b.address ? a.address < b.address : a.size > b.size;
    });
    const uint64_t end = static_cast<uint64_t>(sec.address) + sec.size;
    uint64_t covered = sec.address;
    uint64_t attributed = 0;
    for (size_t i = 0; i < syms.size(); ++i) {
        SizeSymbol s = syms[i];
        if (s.address < covered || s.address >= end)
            continue;
        if (!s.size) {
            uint64_t next = end;
            for (size_t k = i + 1; k < syms.size(); ++k)
                if (syms[k].address > s.address) {
                    next = std::min<uint64_t>(syms[k].address, end);
                    break;
                }
            s.size = static_cast<uint32_t>(next - s.address);
            s.estimated = true;
        }
        s.size = static_cast<uint32_t>(std::min<uint64_t>(s.size, end - s.address));
        if (!s.size)
            continue;
        covered = static_cast<uint64_t>(s.address) + s.size;
        attributed += s.size;
        s.section = sec.name;
        out.push_back(std::move(s));
    }
    if (attributed < sec.size) {
        SizeSymbol rest;
        rest.name = kNoSymbol;
        rest.section = sec.name;
        rest.address = sec.address;
        rest.size = static_cast<uint32_t>(sec.size - attributed);
        out.push_back(std::move(rest));
    }
}

std::optional<SizeProfile> FromElf(const std::vector<uint8_t>& bytes, std::string& error)
{
    SizeProfile p;
    p.format = "elf";
    if (!ElfSections(bytes, p.sections, error))
        return std::nullopt;
    DebugSymbols symbols;
    symbols.LoadFromElf(std::span<const uint8_t>(bytes.data(), bytes.size()));
    DebugLines lines;
    lines.LoadFromElf(std::span<const uint8_t>(bytes.data(), bytes.size()));
    for (const auto& sec : p.sections) {
        std::vector<SizeSymbol> in;
        for (const auto& e : symbols.AllSymbols()) {
            if (e.address < sec.address || e.address >= sec.address + sec.size)
                continue;
            if (!e.section.empty() && e.section != sec.name)
                continue;
            SizeSymbol s;
            s.name = e.name;
            s.address = e.address;
            s.size = e.size;
            if (lines.IsLoaded() && sec.kind == "code")
                if (auto line = lines.ResolveLine(e.address))
                    s.file = line->file;
            in.push_back(std::move(s));
        }
        Attribute(sec, std::move(in), p.symbols);
    }
    return p;
}

std::optional<SizeProfile> FromHunks(const std::vector<uint8_t>& bytes, std::string& error)
{
    const HunkParseResult parsed = HunkParser::Parse(bytes);
    if (!parsed.success) {
        error = parsed.errorMessage.empty() ? "not a hunk executable" : parsed.errorMessage;
        return std::nullopt;
    }
    SizeProfile p;
    p.format = "hunk";
    // The parser lists each block as its own entry under its hunk's index: the CODE/DATA/BSS
    // block, then that hunk's relocations, symbols, debug data.
    std::map<int, std::vector<SizeSymbol>> symbolsByHunk;
    for (const auto& h : parsed.hunks)
        for (size_t i = 0; i < h.symbols.size() && i < h.symbolValues.size(); ++i) {
            SizeSymbol s;
            s.name = h.symbols[i];
            s.address = h.symbolValues[i];
            symbolsByHunk[h.index].push_back(std::move(s));
        }
    for (const auto& h : parsed.hunks) {
        if (h.type != HunkType::Code && h.type != HunkType::Data && h.type != HunkType::BSS)
            continue;
        SizeSection sec;
        sec.name = fmt::format("hunk {}", h.index);
        sec.kind = h.type == HunkType::Code ? "code" : h.type == HunkType::Data ? "data" : "bss";
        sec.size = std::max(h.size, h.allocSize);
        if (!sec.size)
            continue;
        Attribute(sec, symbolsByHunk[h.index], p.symbols);
        p.sections.push_back(std::move(sec));
    }
    if (p.sections.empty()) {
        error = "the executable has no code, data or BSS hunks";
        return std::nullopt;
    }
    return p;
}

std::string Basename(const std::string& path)
{
    const auto slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

} // namespace

std::optional<SizeProfile> BuildSizeProfile(const std::vector<uint8_t>& bytes, std::string& error)
{
    std::optional<SizeProfile> p;
    if (bytes.size() >= 4 && bytes[0] == 0x7F && bytes[1] == 'E' && bytes[2] == 'L' &&
        bytes[3] == 'F')
        p = FromElf(bytes, error);
    else if (HunkParser::IsAmigaExecutable(bytes))
        p = FromHunks(bytes, error);
    else
        error = "neither an ELF file nor an Amiga hunk executable";
    if (p)
        std::stable_sort(p->symbols.begin(), p->symbols.end(),
                         [](const SizeSymbol& a, const SizeSymbol& b) { return a.size > b.size; });
    return p;
}

json SizeProfileToJson(const SizeProfile& p, size_t limit)
{
    std::map<std::string, uint64_t> byKind{{"code", 0}, {"data", 0}, {"bss", 0}};
    json sections = json::array();
    uint64_t total = 0;
    for (const auto& s : p.sections) {
        byKind[s.kind] += s.size;
        total += s.size;
        uint64_t unattributed = 0;
        size_t count = 0;
        for (const auto& sym : p.symbols)
            if (sym.section == s.name) {
                if (sym.name == kNoSymbol)
                    unattributed += sym.size;
                else
                    ++count;
            }
        sections.push_back({{"name", s.name},
                            {"kind", s.kind},
                            {"size", s.size},
                            {"symbols", count},
                            {"noSymbol", unattributed}});
    }
    std::map<std::string, uint64_t> byFile;
    for (const auto& sym : p.symbols)
        if (!sym.file.empty())
            byFile[sym.file] += sym.size;
    std::vector<std::pair<std::string, uint64_t>> files(byFile.begin(), byFile.end());
    std::sort(files.begin(), files.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    json fileRows = json::array();
    for (size_t i = 0; i < files.size() && i < limit; ++i)
        fileRows.push_back({{"file", files[i].first}, {"size", files[i].second}});

    json symbols = json::array();
    size_t named = 0;
    for (const auto& sym : p.symbols) {
        if (sym.name == kNoSymbol)
            continue;
        if (named++ >= limit)
            continue;
        json row{{"name", sym.name},
                 {"section", sym.section},
                 {"address", fmt::format("${:08X}", sym.address)},
                 {"size", sym.size}};
        if (!sym.file.empty())
            row["file"] = sym.file;
        if (sym.estimated)
            row["estimated"] = true;
        symbols.push_back(std::move(row));
    }
    json j{{"format", p.format},     {"total", total},       {"code", byKind["code"]},
           {"data", byKind["data"]}, {"bss", byKind["bss"]}, {"sections", sections},
           {"symbolCount", named},   {"symbols", symbols}};
    if (!fileRows.empty())
        j["files"] = fileRows;
    return j;
}

std::string SizeProfileSpeedscope(const SizeProfile& p, const std::string& name)
{
    std::vector<std::string> names;
    std::map<std::string, int> ids;
    auto id = [&](const std::string& n) {
        auto [it, added] = ids.emplace(n, static_cast<int>(names.size()));
        if (added)
            names.push_back(n);
        return it->second;
    };
    json samples = json::array();
    json weights = json::array();
    uint64_t total = 0;
    for (const auto& sym : p.symbols) {
        json stack = json::array({id(sym.section)});
        if (!sym.file.empty())
            stack.push_back(id(Basename(sym.file)));
        stack.push_back(id(sym.name));
        samples.push_back(std::move(stack));
        weights.push_back(sym.size);
        total += sym.size;
    }
    json frames = json::array();
    for (const auto& n : names)
        frames.push_back({{"name", n}});
    json doc{{"$schema", "https://www.speedscope.app/file-format-schema.json"},
             {"exporter", "Peekaboo"},
             {"name", name},
             {"activeProfileIndex", 0},
             {"shared", {{"frames", frames}}},
             {"profiles", json::array({{{"type", "sampled"},
                                        {"name", name},
                                        {"unit", "bytes"},
                                        {"startValue", 0},
                                        {"endValue", total},
                                        {"samples", samples},
                                        {"weights", weights}}})}};
    return doc.dump();
}

} // namespace adm::core
