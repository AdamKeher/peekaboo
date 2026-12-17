#include "SmcReport.h"

#include <algorithm>

#include <fmt/format.h>

namespace adm::core::smc {

const char* KindKey(int kind)
{
    switch (kind) {
        case OverwroteCode:
            return "overwroteCode";
        case PatchedPrefetch:
            return "patchedPrefetch";
        default:
            return "unknown";
    }
}

const char* KindTitle(int kind)
{
    switch (kind) {
        case OverwroteCode:
            return "Overwrote code that ran";
        case PatchedPrefetch:
            return "Patched the next instruction";
        default:
            return "Unknown";
    }
}

const char* KindWhy(int kind)
{
    switch (kind) {
        case OverwroteCode:
            return "Self-modifying code, or new code loaded over old. A 68020 or later with its "
                   "caches on can still run the old instructions unless the cache is flushed "
                   "(CacheClearU), so this works on an A500 and fails on faster machines.";
        case PatchedPrefetch:
            return "The 68000 has already fetched the word right after the instruction making "
                   "the write, so it runs the old opcode once; 68020s and emulators without "
                   "prefetch run the new one. Behaviour differs between machines.";
        default:
            return "";
    }
}

const char* SourceName(int source)
{
    switch (source) {
        case Cpu:
            return "CPU";
        case Blitter:
            return "Blitter";
        case Disk:
            return "Disk DMA";
        default:
            return "?";
    }
}

const char* SourceKey(int source)
{
    switch (source) {
        case Cpu:
            return "cpu";
        case Blitter:
            return "blitter";
        case Disk:
            return "disk";
        default:
            return "unknown";
    }
}

std::string RangeLabel(const RawEntry& e)
{
    if (e.lo == e.hi)
        return fmt::format("${:06X}", e.lo);
    return fmt::format("${:06X}-${:06X}", e.lo, e.hi);
}

std::string FramesLabel(const RawEntry& e)
{
    if (e.firstFrame == e.lastFrame)
        return fmt::format("frame {}", e.firstFrame);
    return fmt::format("frames {}-{}", e.firstFrame, e.lastFrame);
}

std::string Describe(const RawEntry& e)
{
    const char* words = e.count == 1 ? "word" : "words";
    if (e.kind == PatchedPrefetch)
        return fmt::format("wrote ${:04X} into the prefetched next instruction at ${:06X}{}",
                           e.value, e.firstAddr,
                           e.count > 1 ? fmt::format(" ({} times)", e.count) : std::string());
    return fmt::format("wrote {} {} over code that ran, {}", e.count, words, RangeLabel(e));
}

void SortByCount(std::vector<RawEntry>& entries)
{
    std::stable_sort(entries.begin(), entries.end(),
                     [](const RawEntry& a, const RawEntry& b) { return a.count > b.count; });
}

nlohmann::json ToJson(const Report& r, const std::function<std::string(uint32_t)>* describePc,
                      size_t limit)
{
    using nlohmann::json;
    std::vector<RawEntry> sorted = r.entries;
    SortByCount(sorted);
    json byKind = json::object();
    uint64_t words = 0;
    for (const auto& e : sorted) {
        auto& slot = byKind[KindKey(e.kind)];
        slot = (slot.is_number() ? slot.get<uint64_t>() : 0) + e.count;
        words += e.count;
    }
    json list = json::array();
    for (size_t i = 0; i < sorted.size() && i < limit; ++i) {
        const RawEntry& e = sorted[i];
        json j{{"kind", KindKey(e.kind)},
               {"title", KindTitle(e.kind)},
               {"source", SourceKey(e.source)},
               {"words", e.count},
               {"firstAddr", fmt::format("${:06X}", e.firstAddr)},
               {"range", RangeLabel(e)},
               {"firstValue", fmt::format("${:04X}", e.value)},
               {"firstFrame", e.firstFrame},
               {"lastFrame", e.lastFrame},
               {"description", Describe(e)}};
        if (e.source == Cpu) {
            j["pc"] = fmt::format("${:08X}", e.pc);
            j["inRom"] = e.pc >= 0xF80000u && e.pc < 0x1000000u;
            if (describePc && *describePc)
                j["where"] = (*describePc)(e.pc);
        }
        list.push_back(std::move(j));
    }
    return json{{"on", r.on},
                {"codeWords", r.codeWords},
                {"findings", r.entries.size()},
                {"words", words},
                {"dropped", r.dropped},
                {"byKind", std::move(byKind)},
                {"list", std::move(list)},
                {"truncated", sorted.size() > limit}};
}

} // namespace adm::core::smc
