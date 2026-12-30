#include "McpAgentTools.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include <fmt/format.h>

#include "FrameDigest.h"

namespace adm::core {

using nlohmann::json;

// ---- collect -------------------------------------------------------------------------------

const std::set<std::string>& CollectVerbs()
{
    static const std::set<std::string> verbs{
        "step",         "step_over",        "step_out",   "step_frame",      "end_frame",
        "step_copper",  "step_source",      "resume",     "run_until_frame", "run_until",
        "reverse_step", "reverse_continue", "goto_frame", "rewind"};
    return verbs;
}

std::string ParseCollect(const json& collect, const std::set<std::string>& known,
                         std::vector<CollectCall>& out)
{
    constexpr size_t kMaxCalls = 16;
    out.clear();
    if (!collect.is_array())
        return "collect must be an array of tool names or {tool, args} objects";
    if (collect.size() > kMaxCalls)
        return fmt::format("collect takes at most {} calls", kMaxCalls);
    for (const auto& item : collect) {
        CollectCall call;
        if (item.is_string()) {
            call.tool = item.get<std::string>();
        } else if (item.is_object() && item.contains("tool") && item["tool"].is_string()) {
            call.tool = item["tool"].get<std::string>();
            if (item.contains("args")) {
                if (!item["args"].is_object())
                    return fmt::format("collect: args for {} must be an object", call.tool);
                call.args = item["args"];
            }
            for (const auto& [key, value] : item.items()) {
                (void)value;
                if (key != "tool" && key != "args")
                    return fmt::format("collect: unknown key '{}' (use tool and args)", key);
            }
        } else {
            return "collect entries are tool names or {tool, args} objects";
        }
        if (CollectVerbs().count(call.tool))
            return fmt::format("collect: {} runs the machine, so it cannot be collected",
                               call.tool);
        if (!known.count(call.tool))
            return fmt::format("collect: unknown tool '{}'", call.tool);
        out.push_back(std::move(call));
    }
    return {};
}

// ---- run_until -----------------------------------------------------------------------------

std::string ParseRunUntil(const json& args,
                          const std::function<bool(const json& value, uint32_t& out)>& parseAddr,
                          int64_t defaultTimeoutMs, int64_t maxTimeoutMs, RunUntilPlan& out)
{
    RunUntilPlan plan;
    if (args.contains("pc")) {
        uint32_t a = 0;
        if (!parseAddr(args["pc"], a))
            return "pc: not an address or a known symbol";
        plan.pc = a;
    }
    if (args.contains("pcOutside")) {
        const json& r = args["pcOutside"];
        json lo, hi;
        if (r.is_array() && r.size() == 2) {
            lo = r[0];
            hi = r[1];
        } else if (r.is_object() && r.contains("start") && r.contains("end")) {
            lo = r["start"];
            hi = r["end"];
        } else {
            return "pcOutside is {start, end} or [start, end]: the range is start inclusive, end "
                   "exclusive";
        }
        uint32_t a = 0, b = 0;
        if (!parseAddr(lo, a) || !parseAddr(hi, b))
            return "pcOutside: start and end must be addresses or known symbols";
        if (b <= a)
            return "pcOutside: end must be above start";
        plan.outsideLo = a;
        plan.outsideHi = b;
    }
    if (plan.pc && plan.outsideLo)
        return "pc and pcOutside cannot be combined (the CPU trace follows one at a time)";
    if (args.contains("line")) {
        if (!args["line"].is_number_integer())
            return "line must be an integer";
        const int line = args["line"].get<int>();
        if (line < 0 || line > 400)
            return "line must be between 0 and 400";
        plan.line = line;
    }
    if (args.contains("hpos")) {
        if (!args["hpos"].is_number_integer())
            return "hpos must be an integer";
        const int hpos = args["hpos"].get<int>();
        if (hpos < 0 || hpos > kRunUntilMaxHpos)
            return fmt::format("hpos must be between 0 and {} (colour clocks into the line)",
                               kRunUntilMaxHpos);
        if (!plan.line)
            return "hpos needs line: it is a position within that scanline";
        plan.hpos = hpos;
    }
    if (args.contains("frame")) {
        if (!args["frame"].is_number_integer() || args["frame"].get<int64_t>() < 1)
            return "frame must be a positive integer";
        plan.frame = args["frame"].get<uint64_t>();
    }
    if (args.contains("seconds")) {
        if (!args["seconds"].is_number())
            return "seconds must be a number";
        const double s = args["seconds"].get<double>();
        if (!(s > 0.0) || s > 3600.0)
            return "seconds must be above 0 and at most 3600";
        plan.seconds = s;
    }
    if (args.contains("stableFrames")) {
        if (!args["stableFrames"].is_number_integer())
            return "stableFrames must be an integer";
        const int n = args["stableFrames"].get<int>();
        if (n < 2 || n > kRunUntilMaxStableFrames)
            return fmt::format("stableFrames must be between 2 and {}", kRunUntilMaxStableFrames);
        plan.stableFrames = n;
    }
    plan.maxFrames = kRunUntilDefaultMaxFrames;
    if (args.contains("maxFrames")) {
        if (!args["maxFrames"].is_number_integer())
            return "maxFrames must be a positive integer";
        const int64_t n = args["maxFrames"].get<int64_t>();
        if (n < 1 || n > static_cast<int64_t>(kRunUntilMaxMaxFrames))
            return fmt::format("maxFrames must be between 1 and {}", kRunUntilMaxMaxFrames);
        plan.maxFrames = static_cast<uint64_t>(n);
    }
    if (args.contains("turbo")) {
        if (!args["turbo"].is_boolean())
            return "turbo must be true or false";
        plan.turbo = args["turbo"].get<bool>();
    }
    plan.timeoutMs = defaultTimeoutMs;
    if (args.contains("timeoutMs")) {
        if (!args["timeoutMs"].is_number_integer())
            return "timeoutMs must be an integer";
        const int64_t t = args["timeoutMs"].get<int64_t>();
        if (t < 1 || t > maxTimeoutMs)
            return fmt::format("timeoutMs must be between 1 and {}", maxTimeoutMs);
        plan.timeoutMs = t;
    }
    if (!plan.HasPcCondition() && !plan.line && !plan.frame && !plan.seconds &&
        plan.stableFrames == 0)
        return "give at least one condition: pc, pcOutside, line, frame, seconds or stableFrames";
    out = plan;
    return {};
}

uint64_t RunUntilFrameTarget(const RunUntilPlan& plan, uint64_t currentFrame, double fps,
                             std::string& which)
{
    uint64_t target = currentFrame + plan.maxFrames;
    which = "maxFrames";
    if (plan.seconds) {
        const double rate = fps > 1.0 ? fps : 50.0;
        const auto frames = static_cast<uint64_t>(std::llround(*plan.seconds * rate));
        const uint64_t t = currentFrame + std::max<uint64_t>(frames, 1);
        if (t <= target) {
            target = t;
            which = "seconds";
        }
    }
    if (plan.frame && *plan.frame > currentFrame && *plan.frame <= target) {
        target = *plan.frame;
        which = "frame";
    }
    return target;
}

bool BeamStopHit(const RunUntilPlan& plan, int vpos, int hpos)
{
    if (!plan.line)
        return false;
    if (vpos == *plan.line + 1)
        return true;
    return vpos == *plan.line && hpos >= plan.hpos.value_or(0);
}

std::string RunUntilReason(const RunUntilPlan& plan, const RunUntilStop& stop, uint64_t frameTarget,
                           const std::string& frameTargetWhich)
{
    if (stop.timedOut)
        return "timeout";
    if (plan.stableFrames > 0 && stop.stableHit)
        return "stableFrames";
    if (plan.line && stop.beamHit)
        return "line";
    if (plan.pc && stop.pc == *plan.pc)
        return "pc";
    if (plan.outsideLo && (stop.pc < *plan.outsideLo || stop.pc >= *plan.outsideHi))
        return "pcOutside";
    if (frameTarget && stop.frame >= frameTarget)
        return frameTargetWhich;
    return "break";
}

// ---- timed input ---------------------------------------------------------------------------

std::string ParseInputTime(const json& args, uint64_t currentFrame, double fps,
                           std::optional<uint64_t>& out)
{
    out.reset();
    const bool hasFrame = args.contains("atFrame");
    const bool hasSeconds = args.contains("atSeconds");
    if (hasFrame && hasSeconds)
        return "give atFrame or atSeconds, not both";
    uint64_t frame = 0;
    if (hasFrame) {
        if (!args["atFrame"].is_number_integer() || args["atFrame"].get<int64_t>() < 0)
            return "atFrame must be a frame number (0 or more)";
        frame = args["atFrame"].get<uint64_t>();
    } else if (hasSeconds) {
        if (!args["atSeconds"].is_number() || !(args["atSeconds"].get<double>() >= 0.0) ||
            args["atSeconds"].get<double>() > 86400.0)
            return "atSeconds must be between 0 and 86400 (emulated seconds since frame 0)";
        const double rate = fps > 1.0 ? fps : 50.0;
        frame = static_cast<uint64_t>(std::llround(args["atSeconds"].get<double>() * rate));
    } else {
        return {};
    }
    if (frame < currentFrame)
        return fmt::format("frame {} has already passed (the machine is at frame {})", frame,
                           currentFrame);
    out = frame;
    return {};
}

// ---- move_mouse_to -------------------------------------------------------------------------

int PointerSteer::Axis(int axis, int pos, int target)
{
    // Learn this axis's gain from what the last move did, when it moved the way it was sent.
    if (m_havePos && m_lastSent[axis] != 0) {
        const int moved = pos - m_lastPos[axis];
        if (moved != 0 && (moved > 0) == (m_lastSent[axis] > 0)) {
            const double g = static_cast<double>(moved) / m_lastSent[axis];
            m_gain[axis] = std::clamp(g, 0.05, 16.0);
        }
    }
    const int err = target - pos;
    if (std::abs(err) <= m_tolerance)
        return 0;
    int counts = static_cast<int>(std::lround(err / m_gain[axis]));
    if (counts == 0)
        counts = err > 0 ? 1 : -1;
    return std::clamp(counts, -kMaxCounts, kMaxCounts);
}

PointerSteer::Move PointerSteer::Next(int x, int y, int tx, int ty)
{
    ++m_steps;
    Move m;
    const int ex = tx - x, ey = ty - y;
    if (std::abs(ex) <= m_tolerance && std::abs(ey) <= m_tolerance) {
        m.done = true;
        return m;
    }
    const int error = std::abs(ex) + std::abs(ey);
    if (m_bestError < 0 || error < m_bestError) {
        m_bestError = error;
        m_sinceBest = 0;
    } else if (++m_sinceBest >= kStallSteps) {
        m.stalled = true;
        return m;
    }
    m.dx = Axis(0, x, tx);
    m.dy = Axis(1, y, ty);
    m_lastPos[0] = x;
    m_lastPos[1] = y;
    m_lastSent[0] = m.dx;
    m_lastSent[1] = m.dy;
    m_havePos = true;
    return m;
}

// ---- events --------------------------------------------------------------------------------

namespace {
struct KindName
{
    uint32_t kind;
    const char* name;
};
constexpr KindName kKindNames[] = {{kEventFrame, "frame"},
                                   {kEventStop, "stop"},
                                   {kEventRun, "run"},
                                   {kEventSerial, "serial"},
                                   {kEventMedia, "media"},
                                   {kEventReset, "reset"},
                                   {kEventInterrupt, "interrupt"},
                                   {kEventRegister, "register"},
                                   {kEventCd, "cd"},
                                   {kEventBus, "bus"}};
} // namespace

std::vector<std::string> InterruptCauses(int level, uint16_t intreq, uint16_t intena)
{
    // INTREQ bit -> name, and the level Paula raises for it.
    static constexpr struct
    {
        const char* name;
        int level;
    } kBits[14] = {{"TBE", 1},   {"DSKBLK", 1}, {"SOFT", 1},    {"PORTS", 2}, {"COPER", 3},
                   {"VERTB", 3}, {"BLIT", 3},   {"AUD0", 4},    {"AUD1", 4},  {"AUD2", 4},
                   {"AUD3", 4},  {"RBF", 5},    {"DSKSYNC", 5}, {"EXTER", 6}};
    std::vector<std::string> out;
    if (!(intena & 0x4000)) // INTEN off: Paula raises nothing, so this one came from elsewhere
        return out;
    const uint16_t pending = intreq & intena;
    for (int bit = 0; bit < 14; ++bit)
        if (kBits[bit].level == level && (pending & (1u << bit)))
            out.emplace_back(kBits[bit].name);
    return out;
}

std::string
ParseRegisterFilter(const json& list,
                    const std::function<std::optional<uint16_t>(const std::string&)>& offsetForName,
                    std::set<uint16_t>& out)
{
    out.clear();
    if (!list.is_array() || list.empty())
        return "registers is a non-empty array of register names (\"COLOR00\") or offsets "
               "(\"$180\", \"$DFF180\", 384)";
    for (const auto& r : list) {
        uint32_t off = 0;
        if (r.is_number_unsigned() || r.is_number_integer()) {
            off = r.get<uint32_t>();
        } else if (r.is_string()) {
            std::string s = r.get<std::string>();
            if (const auto byName = offsetForName(s)) {
                out.insert(*byName);
                continue;
            }
            if (!s.empty() && s[0] == '$')
                s = s.substr(1);
            else if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
                s = s.substr(2);
            char* end = nullptr;
            off = static_cast<uint32_t>(std::strtoul(s.c_str(), &end, 16));
            if (s.empty() || !end || *end != '\0')
                return fmt::format("unknown register {}", r.dump());
        } else {
            return fmt::format("unknown register {}", r.dump());
        }
        if (off >= 0xDFF000 && off < 0xDFF200)
            off -= 0xDFF000;
        if (off > 0x1FE || (off & 1))
            return fmt::format("{} is not a custom register (an even offset $000-$1FE, or "
                               "$DFF000-$DFF1FE)",
                               r.dump());
        out.insert(static_cast<uint16_t>(off));
    }
    return {};
}

uint32_t EventKindFromName(const std::string& name)
{
    for (const auto& k : kKindNames)
        if (name == k.name)
            return k.kind;
    return 0;
}

const char* EventKindName(uint32_t kind)
{
    for (const auto& k : kKindNames)
        if (kind == k.kind)
            return k.name;
    return "?";
}

std::vector<std::string> EventKindNames()
{
    std::vector<std::string> names;
    for (const auto& k : kKindNames)
        names.emplace_back(k.name);
    return names;
}

uint64_t McpEventQueue::Push(uint32_t kind, json data)
{
    if (!Wants(kind))
        return 0;
    const uint64_t seq = m_nextSeq++;
    m_events.push_back({seq, kind, std::move(data)});
    while (m_events.size() > m_capacity)
        m_events.pop_front();
    return seq;
}

McpEventQueue::PollResult McpEventQueue::Poll(uint64_t since, size_t max) const
{
    PollResult r;
    r.next = since;
    const uint64_t last = LastSeq();
    if (m_events.empty()) {
        if (last > since) {
            r.missed = last - since;
            r.next = last;
        }
        return r;
    }
    const uint64_t first = m_events.front().seq;
    if (first > since + 1)
        r.missed = first - (since + 1);
    for (const auto& e : m_events) {
        if (e.seq <= since)
            continue;
        if (r.events.size() >= max)
            break;
        json j = e.data.is_object() ? e.data : json::object();
        j["seq"] = e.seq;
        j["kind"] = EventKindName(e.kind);
        r.events.push_back(std::move(j));
        r.next = e.seq;
    }
    if (r.events.empty() && r.missed > 0)
        r.next = first - 1;
    return r;
}

// ---- digests -------------------------------------------------------------------------------

bool CoreVersionAtLeast(const std::string& version, int major, int minor)
{
    int ma = 0, mi = 0;
    if (std::sscanf(version.c_str(), "%d.%d", &ma, &mi) != 2)
        return false;
    return ma > major || (ma == major && mi >= minor);
}

uint64_t HashRgbaRegion(const uint8_t* rgba, int width, int height, int x, int y, int w, int h)
{
    uint64_t hash = Fnv1a64Value(static_cast<uint64_t>(w));
    hash = Fnv1a64Value(static_cast<uint64_t>(h), hash);
    // Not x + w > width: near INT_MAX that sum wraps negative and the check passes.
    if (!rgba || x < 0 || y < 0 || w <= 0 || h <= 0 || x >= width || y >= height || w > width - x ||
        h > height - y)
        return hash;
    for (int row = 0; row < h; ++row) {
        const uint8_t* p = rgba + (static_cast<size_t>(y + row) * width + x) * 4;
        hash = Fnv1a64(p, static_cast<size_t>(w) * 4, hash);
    }
    return hash;
}

} // namespace adm::core
