#include "FrameProfile.h"

#include <algorithm>
#include <memory>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "ProfileExport.h" // kCckMicroseconds
#include "ProgramSymbols.h"

namespace adm::core {

using json = nlohmann::json;

namespace {

constexpr size_t kRecordRows = 64; // per-frame rows kept, before any JSON limit

template <typename Map>
std::vector<std::pair<typename Map::key_type, uint64_t>> SortedByWeight(const Map& m, size_t keep)
{
    std::vector<std::pair<typename Map::key_type, uint64_t>> v(m.begin(), m.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    if (keep && v.size() > keep)
        v.resize(keep);
    return v;
}

double Percent(uint64_t part, uint64_t whole)
{
    return whole ? static_cast<double>(part) * 100.0 / static_cast<double>(whole) : 0.0;
}

} // namespace

ProfileFunction ProfileRegionOf(uint32_t pc)
{
    // The region "starts" are only identities for the call-stack walk, which closes a frame
    // when the start changes; they sit where no function can.
    if (pc < 0x200000)
        return {"[chip RAM]", 0xFFFF0001u, false};
    if (pc < 0xA00000 || pc >= 0x01000000)
        return {"[fast RAM]", 0xFFFF0002u, false};
    if (pc >= 0xC00000 && pc < 0xD80000)
        return {"[slow RAM]", 0xFFFF0003u, false};
    if (pc >= 0xF80000)
        return {"[Kickstart ROM]", 0xFFFF0004u, false};
    if ((pc >= 0xE00000 && pc < 0xE80000) || (pc >= 0xF00000 && pc < 0xF80000))
        return {"[extended ROM]", 0xFFFF0005u, false};
    return {"[other]", 0xFFFF0006u, false};
}

ProfileResolveFn MakeSymbolResolver(const std::vector<ProgramSymbol>& symbols)
{
    struct Sym
    {
        uint32_t addr;
        uint32_t size;
        std::string name;
    };
    auto table = std::make_shared<std::vector<Sym>>();
    const bool anyFunction = std::any_of(symbols.begin(), symbols.end(), [](const auto& s) {
        return s.address && s.kind == ProgramSymbol::Kind::Function;
    });
    for (const auto& s : symbols) {
        if (!s.address)
            continue;
        const bool wanted = anyFunction ? s.kind == ProgramSymbol::Kind::Function
                                        : (s.kind == ProgramSymbol::Kind::Label ||
                                           s.kind == ProgramSymbol::Kind::UserLabel);
        if (wanted)
            table->push_back({*s.address, s.size, s.name});
    }
    std::stable_sort(table->begin(), table->end(),
                     [](const Sym& a, const Sym& b) { return a.addr < b.addr; });
    // Aliases at one address: the first (a sized one when there is one) names it.
    table->erase(std::unique(table->begin(), table->end(),
                             [](const Sym& a, const Sym& b) { return a.addr == b.addr; }),
                 table->end());
    return [table](uint32_t pc) -> ProfileFunction {
        auto it = std::upper_bound(table->begin(), table->end(), pc,
                                   [](uint32_t v, const Sym& s) { return v < s.addr; });
        if (it == table->begin())
            return ProfileRegionOf(pc);
        const Sym& s = *std::prev(it);
        const uint32_t off = pc - s.addr;
        if (s.size ? off >= s.size : off >= 0x10000)
            return ProfileRegionOf(pc);
        return {s.name, s.addr, true};
    };
}

TraceCf ClassifyOpcode(uint16_t op)
{
    if (op == 0x4E75 || op == 0x4E73 || op == 0x4E77 || op == 0x4E74) // RTS RTE RTR RTD
        return TraceCf::Return;
    if ((op & 0xFF00) == 0x6100 || (op & 0xFFC0) == 0x4E80) // BSR, JSR
        return TraceCf::Call;
    if ((op & 0xFFC0) == 0x4EC0) // JMP
        return TraceCf::Jump;
    if ((op & 0xF000) == 0x6000 || (op & 0xF0F8) == 0x50C8) // BRA/Bcc, DBcc
        return TraceCf::Branch;
    return TraceCf::Seq;
}

FrameProfiler::FrameProfiler(ProfileResolveFn resolve) : m_resolve(std::move(resolve)) {}

int FrameProfiler::NameId(const std::string& name)
{
    auto [it, added] = m_nameIds.emplace(name, static_cast<int>(m_names.size()));
    if (added)
        m_names.push_back(name);
    return it->second;
}

int FrameProfiler::Child(int parent, int name)
{
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(parent + 1)) << 32) |
                         static_cast<uint32_t>(name);
    auto [it, added] = m_children.emplace(key, static_cast<int>(m_nodes.size()));
    if (added)
        m_nodes.push_back({parent, name, 0});
    return it->second;
}

const ProfileFunction& FrameProfiler::Resolve(uint32_t pc)
{
    auto it = m_pcCache.find(pc);
    if (it != m_pcCache.end())
        return it->second;
    return m_pcCache.emplace(pc, m_resolve ? m_resolve(pc) : ProfileRegionOf(pc)).first->second;
}

std::string FrameProfiler::StackName(int node) const
{
    std::vector<int> path;
    for (int n = node; n >= 0; n = m_nodes[static_cast<size_t>(n)].parent)
        path.push_back(m_nodes[static_cast<size_t>(n)].name);
    std::string s;
    for (auto it = path.rbegin(); it != path.rend(); ++it) {
        if (!s.empty())
            s += ';';
        s += m_names[static_cast<size_t>(*it)];
    }
    return s;
}

const FrameProfiler::FrameRecord&
FrameProfiler::AddFrame(uint64_t frame, const std::vector<ProfileInstr>& trace, bool overflow)
{
    m_last = FrameRecord{};
    m_last.frame = frame;
    m_last.instructions = trace.size();
    m_last.overflow = overflow;
    ++m_frames;
    m_instructions += trace.size();
    if (overflow)
        ++m_overflowFrames;

    std::vector<TraceStep> steps(trace.size());
    std::unordered_map<int, uint64_t> selfByName;
    uint64_t cycles = 0;
    const uint32_t base = trace.empty() ? 0 : trace.front().cycle;
    for (size_t i = 0; i < trace.size(); ++i) {
        const ProfileInstr& in = trace[i];
        TraceStep& s = steps[i];
        s.pc = in.pc;
        s.sp = in.sp;
        s.len = std::max<uint8_t>(in.len, 2);
        s.cf = ClassifyOpcode(in.op);
        s.startLRef = in.cycle - base;
        const uint32_t next = i + 1 < trace.size() ? trace[i + 1].cycle : in.cycle;
        s.endLRef = next >= in.cycle ? next - base : s.startLRef;
        const uint64_t c = s.endLRef - s.startLRef;
        cycles += c;
        selfByName[NameId(Resolve(in.pc).name)] += c;
        auto& pcStats = m_byPc[in.pc];
        pcStats.cycles += c;
        ++pcStats.count;
    }
    m_last.cycles = cycles;
    m_totalCycles += cycles;
    m_minFrameCycles = m_frames == 1 ? cycles : std::min(m_minFrameCycles, cycles);
    m_maxFrameCycles = std::max(m_maxFrameCycles, cycles);
    for (const auto& [id, c] : selfByName)
        m_selfByName[id] += c;
    for (const auto& [id, c] : SortedByWeight(selfByName, kRecordRows))
        m_last.functions.emplace_back(m_names[static_cast<size_t>(id)], c);
    if (trace.empty())
        return m_last;

    // The calls: the flame chart's walk, then each call's own time (its span less its callees')
    // charged to its path from the frame's outermost call.
    m_stack.Update(steps, [this](uint32_t pc) {
        const ProfileFunction& f = Resolve(pc);
        return CallStackProfiler::ResolvedFn{f.start, f.name, f.symbol};
    });
    std::vector<CallFrame> frames = m_stack.Frames();
    std::sort(frames.begin(), frames.end(), [](const CallFrame& a, const CallFrame& b) {
        return a.startLRef != b.startLRef ? a.startLRef < b.startLRef : a.depth < b.depth;
    });
    std::vector<size_t> chainFrame;
    std::vector<int> chainNode;
    std::vector<uint64_t> childTime(frames.size(), 0);
    std::vector<int> nodeOf(frames.size(), 0);
    for (size_t k = 0; k < frames.size(); ++k) {
        const CallFrame& f = frames[k];
        const size_t depth = std::min(static_cast<size_t>(std::max(f.depth, 0)), chainFrame.size());
        chainFrame.resize(depth);
        chainNode.resize(depth);
        const int parentNode = depth ? chainNode[depth - 1] : -1;
        const int node = Child(parentNode, NameId(f.name.empty() ? "[unknown]" : f.name));
        if (depth)
            childTime[chainFrame[depth - 1]] += f.endLRef - f.startLRef;
        chainFrame.push_back(k);
        chainNode.push_back(node);
        nodeOf[k] = node;
    }
    std::unordered_map<int, uint64_t> selfByNode;
    for (size_t k = 0; k < frames.size(); ++k) {
        const uint64_t span = frames[k].endLRef - frames[k].startLRef;
        const uint64_t self = span - std::min(span, childTime[k]);
        if (!self)
            continue;
        m_nodes[static_cast<size_t>(nodeOf[k])].self += self;
        selfByNode[nodeOf[k]] += self;
    }
    for (const auto& [node, c] : SortedByWeight(selfByNode, kRecordRows))
        m_last.stacks.emplace_back(StackName(node), c);
    return m_last;
}

json FrameProfiler::FrameJson(const FrameRecord& r, size_t limit)
{
    json functions = json::array();
    for (size_t i = 0; i < r.functions.size() && i < limit; ++i)
        functions.push_back({r.functions[i].first, r.functions[i].second});
    json stacks = json::array();
    for (size_t i = 0; i < r.stacks.size() && i < limit; ++i)
        stacks.push_back({r.stacks[i].first, r.stacks[i].second});
    json j{{"frame", r.frame},
           {"instructions", r.instructions},
           {"cycles", r.cycles},
           {"functions", functions},
           {"stacks", stacks}};
    if (r.overflow)
        j["overflow"] = true;
    return j;
}

json FrameProfiler::SummaryJson(size_t limit) const
{
    json functions = json::array();
    for (const auto& [id, c] : SortedByWeight(m_selfByName, limit))
        functions.push_back({{"name", m_names[static_cast<size_t>(id)]},
                             {"cycles", c},
                             {"percent", Percent(c, m_totalCycles)}});

    json pcs = json::array();
    for (const auto& [pc, c] : [&] {
             std::unordered_map<uint32_t, uint64_t> byCycles;
             for (const auto& [p, s] : m_byPc)
                 byCycles[p] = s.cycles;
             return SortedByWeight(byCycles, limit);
         }()) {
        const auto cached = m_pcCache.find(pc);
        const ProfileFunction fn = cached != m_pcCache.end() ? cached->second : ProfileRegionOf(pc);
        json row{{"pc", fmt::format("${:08X}", pc)},
                 {"where", fn.symbol ? fmt::format("{}+${:X}", fn.name, pc - fn.start) : fn.name},
                 {"cycles", c},
                 {"count", m_byPc.at(pc).count},
                 {"percent", Percent(c, m_totalCycles)}};
        pcs.push_back(std::move(row));
    }

    std::unordered_map<int, uint64_t> byNode;
    for (size_t n = 0; n < m_nodes.size(); ++n)
        if (m_nodes[n].self)
            byNode[static_cast<int>(n)] = m_nodes[n].self;
    json stacks = json::array();
    for (const auto& [node, c] : SortedByWeight(byNode, limit))
        stacks.push_back(
            {{"stack", StackName(node)}, {"cycles", c}, {"percent", Percent(c, m_totalCycles)}});

    const double avg = m_frames ? static_cast<double>(m_totalCycles) / m_frames : 0.0;
    json j{{"frames", m_frames},
           {"instructions", m_instructions},
           {"cycles", m_totalCycles},
           {"cyclesPerFrame", {{"min", m_minFrameCycles}, {"avg", avg}, {"max", m_maxFrameCycles}}},
           {"functions", functions},
           {"pcs", pcs},
           {"stacks", stacks}};
    if (m_overflowFrames)
        j["overflowFrames"] = m_overflowFrames;
    return j;
}

std::string FrameProfiler::Speedscope(const std::string& name) const
{
    json frames = json::array();
    for (const auto& n : m_names)
        frames.push_back({{"name", n}});
    json samples = json::array();
    json weights = json::array();
    double total = 0.0;
    for (const auto& node : m_nodes) {
        if (!node.self)
            continue;
        std::vector<int> path;
        for (const Node* n = &node;; n = &m_nodes[static_cast<size_t>(n->parent)]) {
            path.push_back(n->name);
            if (n->parent < 0)
                break;
        }
        std::reverse(path.begin(), path.end());
        const double us = static_cast<double>(node.self) * profile_export::kCckMicroseconds;
        samples.push_back(path);
        weights.push_back(us);
        total += us;
    }
    json doc{{"$schema", "https://www.speedscope.app/file-format-schema.json"},
             {"exporter", "Peekaboo"},
             {"name", name},
             {"activeProfileIndex", 0},
             {"shared", {{"frames", frames}}},
             {"profiles", json::array({{{"type", "sampled"},
                                        {"name", name},
                                        {"unit", "microseconds"},
                                        {"startValue", 0},
                                        {"endValue", total},
                                        {"samples", samples},
                                        {"weights", weights}}})}};
    return doc.dump();
}

} // namespace adm::core
