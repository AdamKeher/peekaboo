#include "ProfileExport.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "CpuTraceHistory.h"
#include "DebugLines.h"

namespace adm::core::profile_export {

namespace {

using nlohmann::json;

std::string FrameName(const CallFrame& f)
{
    return f.name.empty() ? fmt::format("${:08X}", f.funcAddress) : f.name;
}

double Us(uint32_t lRef) { return static_cast<double>(lRef) * kCckMicroseconds; }

// Function names come from the program's symbols and DWARF, which need not be UTF-8: a strict
// dump would throw on them (and the Frame Scrubber's export catches nothing).
std::string Dump(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

} // namespace

std::string Speedscope(const std::vector<CallFrame>& frames, const std::string& name)
{
    // One shared frame per distinct name.
    std::map<std::string, int> index;
    json shared = json::array();
    struct Ev
    {
        uint32_t at;
        bool open;
        int depth;
        int frame;
        size_t order; // creation order, to keep siblings in sequence
    };
    std::vector<Ev> events;
    uint32_t lo = UINT32_MAX, hi = 0;
    for (size_t i = 0; i < frames.size(); ++i) {
        const CallFrame& f = frames[i];
        if (f.endLRef <= f.startLRef)
            continue;
        const std::string n = FrameName(f);
        auto [it, added] = index.emplace(n, static_cast<int>(shared.size()));
        if (added)
            shared.push_back({{"name", n}});
        events.push_back({f.startLRef, true, f.depth, it->second, i});
        events.push_back({f.endLRef, false, f.depth, it->second, i});
        lo = std::min(lo, f.startLRef);
        hi = std::max(hi, f.endLRef);
    }
    // At one instant: closes before opens, the deepest close first and the shallowest open
    // first, which is the order a stack unwinds and grows in.
    std::sort(events.begin(), events.end(), [](const Ev& a, const Ev& b) {
        if (a.at != b.at)
            return a.at < b.at;
        if (a.open != b.open)
            return !a.open;
        if (a.depth != b.depth)
            return a.open ? a.depth < b.depth : a.depth > b.depth;
        return a.open ? a.order < b.order : a.order > b.order;
    });
    json evs = json::array();
    for (const Ev& e : events)
        evs.push_back({{"type", e.open ? "O" : "C"}, {"frame", e.frame}, {"at", Us(e.at)}});
    if (events.empty())
        lo = hi = 0;
    json doc{{"$schema", "https://www.speedscope.app/file-format-schema.json"},
             {"shared", {{"frames", shared}}},
             {"profiles", json::array({{{"type", "evented"},
                                        {"name", name},
                                        {"unit", "microseconds"},
                                        {"startValue", Us(lo)},
                                        {"endValue", Us(hi)},
                                        {"events", evs}}})},
             {"name", name},
             {"activeProfileIndex", 0},
             {"exporter", "Peekaboo"}};
    return Dump(doc);
}

std::string ChromeTrace(const std::vector<CallFrame>& frames, const std::string& name)
{
    json evs = json::array();
    evs.push_back(
        {{"name", "process_name"}, {"ph", "M"}, {"pid", 1}, {"args", {{"name", "Amiga CPU"}}}});
    evs.push_back(
        {{"name", "thread_name"}, {"ph", "M"}, {"pid", 1}, {"tid", 1}, {"args", {{"name", name}}}});
    for (const CallFrame& f : frames) {
        if (f.endLRef <= f.startLRef)
            continue;
        json args{{"depth", f.depth}, {"cck", f.endLRef - f.startLRef}};
        if (f.funcAddress)
            args["address"] = fmt::format("${:08X}", f.funcAddress);
        evs.push_back({{"name", FrameName(f)},
                       {"ph", "X"},
                       {"ts", Us(f.startLRef)},
                       {"dur", Us(f.endLRef) - Us(f.startLRef)},
                       {"pid", 1},
                       {"tid", 1},
                       {"args", args}});
    }
    return Dump(json{{"traceEvents", evs}, {"displayTimeUnit", "ns"}});
}

std::string Lcov(const DebugLines& lines, const ToRuntimeFn& toRuntime,
                 const std::unordered_map<uint32_t, uint64_t>& pcHits, LcovStats& stats,
                 const std::string& testName)
{
    stats = {};
    // The executed PCs in order, so a line's range is two binary searches.
    std::vector<std::pair<uint32_t, uint64_t>> pcs(pcHits.begin(), pcHits.end());
    std::sort(pcs.begin(), pcs.end());
    auto hitsIn = [&pcs](uint32_t lo, uint32_t hi) {
        uint64_t n = 0;
        auto it = std::lower_bound(pcs.begin(), pcs.end(), std::make_pair(lo, uint64_t{0}));
        for (; it != pcs.end() && it->first < hi; ++it)
            n += it->second;
        return n;
    };

    // file -> line -> hits (a line found with no hits stays at 0)
    std::map<uint32_t, std::map<uint32_t, uint64_t>> byFile;
    lines.ForEachRange([&](uint32_t lo, uint32_t hi, uint32_t fileId, uint32_t line) {
        uint32_t rlo = lo, rhi = hi;
        if (toRuntime) {
            const auto a = toRuntime(lo);
            const auto b = toRuntime(hi - 1);
            if (!a || !b)
                return;
            rlo = *a;
            rhi = *b + 1;
        }
        byFile[fileId][line] += hitsIn(rlo, rhi);
    });

    std::string out;
    const auto& files = lines.Files();
    for (const auto& [fileId, perLine] : byFile) {
        if (fileId >= files.size())
            continue;
        ++stats.files;
        out += "TN:" + testName + "\n";
        out += "SF:" + files[fileId] + "\n";
        size_t hit = 0;
        for (const auto& [line, hits] : perLine) {
            out += fmt::format("DA:{},{}\n", line, hits);
            if (hits)
                ++hit;
        }
        out += fmt::format("LF:{}\nLH:{}\nend_of_record\n", perLine.size(), hit);
        stats.lines += perLine.size();
        stats.hit += hit;
    }
    return out;
}

size_t WriteTrace(const CpuTraceHistory& history, std::ostream& out, uint64_t frame, bool jsonLines,
                  const std::function<std::string(uint32_t pc)>& disasm)
{
    size_t n = 0;
    std::unordered_map<uint32_t, std::string> names; // disassembly is per PC, not per record
    history.ForEach([&](const CpuTraceRecord& r) {
        if (frame && r.frame != frame)
            return;
        std::string bytes;
        for (int i = 0; i < r.rawLen; ++i)
            bytes += fmt::format("{:02X}", r.raw[i]);
        std::string text;
        if (disasm) {
            auto it = names.find(r.pc);
            if (it == names.end())
                it = names.emplace(r.pc, disasm(r.pc)).first;
            text = it->second;
        }
        if (jsonLines) {
            json j{{"seq", r.seq},   {"frame", r.frame},
                   {"lRef", r.lRef}, {"vpos", r.vpos},
                   {"hpos", r.hpos}, {"pc", fmt::format("{:08X}", r.pc)},
                   {"bytes", bytes}, {"sr", fmt::format("{:04X}", r.sr)}};
            json d = json::array(), a = json::array();
            for (int i = 0; i < 8; ++i) {
                d.push_back(fmt::format("{:08X}", r.d[i]));
                a.push_back(fmt::format("{:08X}", r.a[i]));
            }
            j["d"] = d;
            j["a"] = a;
            if (!text.empty())
                j["text"] = text;
            out << Dump(j) << '\n';
        } else {
            out << fmt::format("{:>8} {:>6} {:3}:{:3} {:08X} {:<20} {:<32} SR={:04X}", r.frame,
                               r.lRef, r.vpos, r.hpos, r.pc, bytes, text, r.sr);
            for (int i = 0; i < 8; ++i)
                out << fmt::format(" D{}={:08X}", i, r.d[i]);
            for (int i = 0; i < 8; ++i)
                out << fmt::format(" A{}={:08X}", i, r.a[i]);
            out << '\n';
        }
        ++n;
    });
    return n;
}

nlohmann::json Export(const Sources& s, const std::string& kind, const std::string& path,
                      uint64_t frame)
{
    if (path.empty())
        return {{"error", "a file name is needed"}};
    std::string body;
    json result{{"ok", true}, {"kind", kind}, {"path", path}};
    const bool trace = kind == "trace" || kind == "trace-jsonl";
    if (kind == "lcov") {
        if (!s.lines || !s.lines->IsLoaded())
            return {{"error", "no source line table: load a program with debug info first"}};
        if (!s.toRuntime)
            return {{"error", "the program is not relocated, so trace PCs cannot be matched to its "
                              "lines"}};
        if (!s.history || s.history->Size() == 0)
            return {{"error", "the CPU trace history is empty: turn it on (TRACE ON, "
                              "configure_cpu_trace_history) and run the code first"}};
        LcovStats st;
        body = Lcov(*s.lines, s.toRuntime, s.history->PcHits(frame), st);
        result["files"] = st.files;
        result["lines"] = st.lines;
        result["hit"] = st.hit;
    } else if (kind == "speedscope" || kind == "chrome") {
        if (!s.flame)
            return {{"error", "the profiler is unavailable here"}};
        const std::vector<CallFrame> frames = s.flame();
        if (frames.empty())
            return {{"error", "no call frames: turn the CPU trace on and run a frame first"}};
        const std::string name = fmt::format("Peekaboo frame {}", s.frame);
        body = kind == "chrome" ? ChromeTrace(frames, name) : Speedscope(frames, name);
        result["calls"] = frames.size();
        result["frame"] = s.frame;
    } else if (!trace) {
        return {{"error", "kind must be lcov, speedscope, chrome, trace or trace-jsonl"}};
    } else if (!s.history || s.history->Size() == 0) {
        return {{"error", "the CPU trace history is empty: turn it on and run first"}};
    }

    std::ofstream out(std::filesystem::u8path(path), std::ios::binary);
    if (!out)
        return {{"error", "cannot write " + path}};
    if (trace)
        result["instructions"] =
            WriteTrace(*s.history, out, frame, kind == "trace-jsonl", s.disasm);
    else
        out << body;
    out.close(); // writes the last of it: a full disk shows up here
    if (out.fail())
        return {{"error", "writing " + path + " failed"}};
    return result;
}

} // namespace adm::core::profile_export
