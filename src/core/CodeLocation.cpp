#include "CodeLocation.h"

#include "DebugLines.h"
#include "SourceDebugContext.h"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <charconv>

namespace adm::core {

namespace {

std::string Trim(std::string_view s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
        s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.remove_suffix(1);
    return std::string(s);
}

/// $hex, 0xhex or decimal.
bool ParseOffset(std::string_view s, uint32_t& out)
{
    int base = 10;
    if (!s.empty() && s.front() == '$') {
        s.remove_prefix(1);
        base = 16;
    } else if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2);
        base = 16;
    }
    if (s.empty())
        return false;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out, base);
    return ec == std::errc() && p == s.data() + s.size();
}

std::string NearbyLines(const std::vector<uint32_t>& lines)
{
    if (lines.empty())
        return {};
    std::string s = " (lines with code nearby:";
    for (size_t i = 0; i < lines.size() && i < 8; ++i)
        s += fmt::format(" {}", lines[i]);
    return s + ")";
}

CodeLocation ResolveFileLine(const std::string& file, uint32_t line, const SourceDebugContext& ctx)
{
    CodeLocation out;
    if (!ctx.lines || !ctx.lines->IsLoaded()) {
        out.error = "no line table is loaded (no sibling .elf with DWARF line info)";
        return out;
    }
    const LineLookup lookup = ctx.lines->ResolveLineToAddresses(file, line);
    switch (lookup.status) {
        case LineLookupStatus::Exact:
            out.description = fmt::format("{}:{}", file, line);
            break;
        case LineLookupStatus::MovedForward:
            out.description =
                fmt::format("{}:{} (line {} has no code)", file, lookup.resolvedLine, line);
            break;
        case LineLookupStatus::NoCode:
            out.error = fmt::format("line {} of {} generated no code{}", line, file,
                                    NearbyLines(lookup.nearbyLines));
            return out;
        case LineLookupStatus::FileUnknown:
            out.error = fmt::format("no file matching \"{}\" in the line table", file);
            return out;
        case LineLookupStatus::FileNotCovered:
            out.error = fmt::format("\"{}\" is in the line table but its unit has no rows", file);
            return out;
    }
    for (const LineSite& site : lookup.sites) {
        if (auto rt = ctx.ToRuntime(site.lo))
            out.addresses.push_back(*rt);
    }
    if (out.addresses.empty()) {
        out.error = fmt::format("{}:{} has code, but the program is not placed in memory yet "
                                "(run it first)",
                                file, line);
        return out;
    }
    std::sort(out.addresses.begin(), out.addresses.end());
    out.addresses.erase(std::unique(out.addresses.begin(), out.addresses.end()),
                        out.addresses.end());
    if (out.addresses.size() > 1)
        out.description += fmt::format(", {} places", out.addresses.size());
    out.ok = true;
    return out;
}

} // namespace

bool LooksLikeCodeLocation(std::string_view spec)
{
    const std::string s = Trim(spec);
    if (s.empty())
        return false;
    if (s.find(':') != std::string::npos)
        return true;
    return std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_';
}

CodeLocation ResolveCodeLocation(std::string_view spec, const SourceDebugContext& ctx,
                                 const std::vector<ProgramSymbol>& symbols)
{
    CodeLocation out;
    const std::string s = Trim(spec);
    if (s.empty()) {
        out.error = "no location given";
        return out;
    }

    // file:line - the line is what follows the last colon (a Windows path has one too).
    if (const size_t colon = s.rfind(':'); colon != std::string::npos) {
        const std::string file = Trim(std::string_view(s).substr(0, colon));
        const std::string_view lineText = std::string_view(s).substr(colon + 1);
        uint32_t line = 0;
        auto [p, ec] = std::from_chars(lineText.data(), lineText.data() + lineText.size(), line);
        if (file.empty() || ec != std::errc() || p != lineText.data() + lineText.size() ||
            line == 0) {
            out.error = fmt::format("\"{}\" is not file:line", s);
            return out;
        }
        return ResolveFileLine(file, line, ctx);
    }

    // symbol or symbol+offset
    std::string name = s;
    uint32_t offset = 0;
    if (const size_t plus = s.find('+'); plus != std::string::npos) {
        name = Trim(std::string_view(s).substr(0, plus));
        if (!ParseOffset(Trim(std::string_view(s).substr(plus + 1)), offset)) {
            out.error = fmt::format("bad offset in \"{}\"", s);
            return out;
        }
    }
    const ProgramSymbol* sym = FindSymbolByName(symbols, name);
    if (!sym) {
        out.error = fmt::format("no symbol named \"{}\"", name);
        return out;
    }
    if (!sym->address) {
        out.error =
            fmt::format("{} is not placed in memory yet (run the program first)", sym->name);
        return out;
    }
    out.addresses.push_back(*sym->address + offset);
    out.description = offset ? fmt::format("{}+${:X}", sym->name, offset) : std::string(sym->name);
    out.ok = true;
    return out;
}

} // namespace adm::core
