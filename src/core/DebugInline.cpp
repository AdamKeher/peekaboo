#include "DebugInline.h"
#include "DwarfReader.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <unordered_map>

namespace adm::core {

using namespace dwarf;

bool DebugInline::LoadFromElf(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        Clear();
        return false;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
    return LoadFromElf(bytes);
}

bool DebugInline::LoadFromElf(std::span<const uint8_t> data)
{
    Clear();
    if (data.size() < 52 || std::memcmp(data.data(), kElfMag, 4) != 0)
        return false;
    if (data[kEiClass] != kElfClass32 || data[kEiData] != kElfData2Msb)
        return false;

    auto beU16 = [&](size_t o) { return static_cast<uint16_t>((data[o] << 8) | data[o + 1]); };
    auto beU32 = [&](size_t o) {
        return (static_cast<uint32_t>(data[o]) << 24) | (static_cast<uint32_t>(data[o + 1]) << 16) |
               (static_cast<uint32_t>(data[o + 2]) << 8) | static_cast<uint32_t>(data[o + 3]);
    };

    const uint32_t shoff = beU32(0x20);
    const uint16_t shentsize = beU16(0x2e);
    const uint16_t shnum = beU16(0x30);
    const uint16_t shstrndx = beU16(0x32);
    if (shentsize < kShdrSize || shnum == 0 || shstrndx >= shnum)
        return false;
    if (shoff == 0 || shoff > data.size() ||
        static_cast<uint64_t>(shnum) * shentsize > data.size() - shoff)
        return false;

    const size_t shstrSh = shoff + static_cast<size_t>(shstrndx) * shentsize;
    const size_t shstrOff = beU32(shstrSh + kShOffset);
    const size_t shstrSize = beU32(shstrSh + kShSize);
    if (shstrOff > data.size() || shstrSize > data.size() - shstrOff)
        return false;

    std::span<const uint8_t> info, abbrev, str, lineStr, rnglists;
    for (uint16_t i = 0; i < shnum; ++i) {
        const size_t sh = shoff + static_cast<size_t>(i) * shentsize;
        uint32_t nameOff = beU32(sh + kShName);
        std::string name = (nameOff < shstrSize) ? StrAt(data.subspan(shstrOff, shstrSize), nameOff)
                                                 : std::string();
        const size_t off = beU32(sh + kShOffset);
        const size_t sz = beU32(sh + kShSize);
        if (off > data.size() || sz > data.size() - off)
            continue;
        auto sec = data.subspan(off, sz);
        if (name == ".debug_info")
            info = sec;
        else if (name == ".debug_abbrev")
            abbrev = sec;
        else if (name == ".debug_str")
            str = sec;
        else if (name == ".debug_line_str")
            lineStr = sec;
        else if (name == ".debug_rnglists")
            rnglists = sec;
    }
    if (info.empty() || abbrev.empty())
        return false;

    // A scope (subprogram / inlined subroutine) with a PC range, before name resolution.
    struct Scope
    {
        uint64_t dieOff;
        uint64_t origin; // abstract_origin / specification target, 0 if none
        int depth;
        std::vector<std::pair<uint32_t, uint32_t>> ranges;
        std::string inlineName; // DW_AT_name on the DIE itself, if any
        // Call site of this inlined body, in its caller. stmtList identifies the CU's line
        // program, which is what DW_AT_call_file indexes into.
        uint64_t callFile = 0;
        uint32_t callLine = 0;
        uint64_t stmtList = 0;
        bool haveCallSite = false;
    };
    std::vector<Scope> scopes;
    std::unordered_map<uint64_t, std::string> nameMap; // die offset -> DW_AT_name
    std::unordered_map<uint64_t, uint64_t> originMap;  // die offset -> origin die offset
    std::unordered_map<size_t, AbbrevTable> abbrevCache;

    // Walk every compilation unit.
    size_t cuStart = 0;
    while (cuStart + 4 <= info.size()) {
        Cursor c(info, cuStart, info.size());
        uint32_t unitLen = c.U32();
        if (unitLen == 0xFFFFFFFFu || unitLen == 0)
            break; // 64-bit DWARF unsupported / malformed
        const size_t cuEnd = c.Pos() + unitLen;
        if (cuEnd > info.size())
            break;
        const uint16_t version = c.U16();
        if (version != 5) {
            cuStart = cuEnd;
            continue;
        }
        c.U8(); // unit_type
        const uint32_t addrSize = c.U8();
        const uint32_t abbrevOff = c.U32();

        auto itA = abbrevCache.find(abbrevOff);
        if (itA == abbrevCache.end())
            itA = abbrevCache.emplace(abbrevOff, ParseAbbrev(abbrev, abbrevOff)).first;
        const AbbrevTable& table = itA->second;

        uint32_t cuLowPc = 0;
        uint64_t cuStmtList = 0;
        std::vector<bool> treeStack; // per open DIE: is it a scope (subprogram/inlined)?

        while (c.Pos() < cuEnd && c.Ok()) {
            const uint64_t dieOff = c.Pos();
            uint64_t code = c.Uleb();
            if (code == 0) {
                if (!treeStack.empty())
                    treeStack.pop_back();
                continue;
            }
            auto itD = table.find(code);
            if (itD == table.end())
                break; // corrupt — stop this CU
            const AbbrevDecl& decl = itD->second;

            std::string dieName;
            bool haveName = false;
            uint64_t origin = 0;
            bool haveOrigin = false;
            uint64_t lowpc = 0, highpc = 0, rangesOff = 0;
            bool haveLow = false, haveHigh = false, highIsOffset = true, haveRanges = false;
            uint64_t callFile = 0;
            uint32_t callLine = 0;
            bool haveCallFile = false, haveCallLine = false;

            for (const AttrSpec& a : decl.attrs) {
                FormVal fv = ReadForm(c, a.form, addrSize, a.implicitConst, str, lineStr);
                switch (a.attr) {
                    case kAtName:
                        if (fv.haveStr) {
                            dieName = std::move(fv.str);
                            haveName = true;
                        }
                        break;
                    case kAtAbstractOrigin:
                    case kAtSpecification:
                        origin = (a.form == kFormRefAddr) ? fv.num : (cuStart + fv.num);
                        haveOrigin = true;
                        break;
                    case kAtLowPc:
                        lowpc = fv.num;
                        haveLow = true;
                        break;
                    case kAtHighPc:
                        highpc = fv.num;
                        haveHigh = true;
                        highIsOffset = (a.form != kFormAddr);
                        break;
                    case kAtRanges:
                        rangesOff = fv.num;
                        haveRanges = true;
                        break;
                    case kAtCallFile:
                        callFile = fv.num;
                        haveCallFile = true;
                        break;
                    case kAtCallLine:
                        callLine = static_cast<uint32_t>(fv.num);
                        haveCallLine = true;
                        break;
                    case kAtStmtList:
                        if (decl.tag == kTagCompileUnit)
                            cuStmtList = fv.num;
                        break;
                    default:
                        break;
                }
            }
            if (!c.Ok())
                break;

            if (haveName)
                nameMap[dieOff] = dieName;
            if (haveOrigin)
                originMap[dieOff] = origin;
            if (decl.tag == kTagCompileUnit && haveLow)
                cuLowPc = static_cast<uint32_t>(lowpc);

            const bool isScope = (decl.tag == kTagSubprogram || decl.tag == kTagInlinedSubroutine);
            if (isScope) {
                int depth = 0;
                for (bool s : treeStack)
                    if (s)
                        ++depth;

                std::vector<std::pair<uint32_t, uint32_t>> ranges;
                if (haveLow && haveHigh) {
                    uint32_t hi = highIsOffset ? static_cast<uint32_t>(lowpc + highpc)
                                               : static_cast<uint32_t>(highpc);
                    if (hi > lowpc)
                        ranges.emplace_back(static_cast<uint32_t>(lowpc), hi);
                } else if (haveRanges && !rnglists.empty()) {
                    ParseRnglist(rnglists, rangesOff, cuLowPc, ranges);
                }
                if (!ranges.empty()) {
                    Scope sc;
                    sc.dieOff = dieOff;
                    sc.origin = haveOrigin ? origin : 0;
                    sc.depth = depth;
                    sc.ranges = std::move(ranges);
                    sc.inlineName = haveName ? dieName : std::string();
                    sc.callFile = callFile;
                    sc.callLine = callLine;
                    sc.stmtList = cuStmtList;
                    sc.haveCallSite = haveCallFile && haveCallLine;
                    scopes.push_back(std::move(sc));
                }
            }

            if (decl.hasChildren)
                treeStack.push_back(isScope);
        }

        cuStart = cuEnd;
    }

    // Resolve each scope's name, following abstract_origin / specification chains.
    auto resolveName = [&](uint64_t start) -> std::string {
        uint64_t cur = start;
        for (int hop = 0; hop < 8; ++hop) {
            auto n = nameMap.find(cur);
            if (n != nameMap.end())
                return n->second;
            auto o = originMap.find(cur);
            if (o == originMap.end())
                break;
            cur = o->second;
        }
        return {};
    };

    // Intern names and bucket intervals by inline depth.
    std::unordered_map<std::string, uint32_t> nameIds;
    auto intern = [&](const std::string& nm) -> uint32_t {
        auto it = nameIds.find(nm);
        if (it != nameIds.end())
            return it->second;
        uint32_t id = static_cast<uint32_t>(m_names.size());
        m_names.push_back(nm);
        nameIds.emplace(nm, id);
        return id;
    };

    for (const Scope& sc : scopes) {
        std::string nm = sc.inlineName;
        if (nm.empty() && sc.origin)
            nm = resolveName(sc.origin);
        if (nm.empty())
            nm = "?";
        const uint32_t nameId = intern(nm);
        if (static_cast<int>(m_byDepth.size()) <= sc.depth)
            m_byDepth.resize(sc.depth + 1);
        for (const auto& r : sc.ranges)
            m_byDepth[sc.depth].push_back({r.first, r.second, nameId, sc.stmtList, sc.callFile,
                                           sc.callLine, sc.haveCallSite});
    }
    for (auto& depth : m_byDepth)
        std::sort(depth.begin(), depth.end(),
                  [](const Interval& a, const Interval& b) { return a.lo < b.lo; });

    return !m_byDepth.empty();
}

void DebugInline::Clear()
{
    m_byDepth.clear();
    m_names.clear();
}

size_t DebugInline::ScopeCount() const
{
    size_t n = 0;
    for (const auto& d : m_byDepth)
        n += d.size();
    return n;
}

std::vector<DebugInline::InlineLevel> DebugInline::ResolveInlineLevels(uint32_t linkAddr) const
{
    std::vector<InlineLevel> out;
    for (const auto& depth : m_byDepth) {
        // Last interval with lo <= linkAddr.
        auto it = std::upper_bound(depth.begin(), depth.end(), linkAddr,
                                   [](uint32_t p, const Interval& iv) { return p < iv.lo; });
        if (it == depth.begin())
            break;
        --it;
        if (linkAddr >= it->lo && linkAddr < it->hi) {
            InlineLevel lv;
            lv.name = m_names[it->nameId];
            lv.stmtList = it->stmtList;
            lv.callFile = it->callFile;
            lv.callLine = it->callLine;
            lv.haveCallSite = it->haveCallSite;
            out.push_back(std::move(lv));
        } else {
            break; // gap at this depth — the inline stack ends here
        }
    }
    return out;
}

std::vector<std::string> DebugInline::ResolveInlineStack(uint32_t linkAddr) const
{
    std::vector<std::string> out;
    for (const InlineLevel& lv : ResolveInlineLevels(linkAddr))
        out.push_back(lv.name);
    return out;
}

} // namespace adm::core
