#include "FrameTiming.h"

#include <algorithm>
#include <cctype>
#include <cmath>

#include <fmt/format.h>

namespace adm::core {

const char* FrameTimingModeName(FrameTimingMode mode)
{
    switch (mode) {
        case FrameTimingMode::On:
            return "on";
        case FrameTimingMode::FollowStart:
            return "start";
        default:
            return "off";
    }
}

std::optional<FrameTimingMode> ParseFrameTimingMode(std::string_view text)
{
    std::string t(text);
    std::transform(t.begin(), t.end(), t.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (t == "off")
        return FrameTimingMode::Off;
    if (t == "on")
        return FrameTimingMode::On;
    if (t == "start")
        return FrameTimingMode::FollowStart;
    return std::nullopt;
}

void FrameTimingLog::Add(const FrameTimingRecord& r)
{
    if (r.phase < 0 || r.phase >= kPhases)
        return;
    if (!m_lastFrame || *m_lastFrame != r.frame) {
        ++m_frames;
        m_lastFrame = r.frame;
    }
    FrameTimingPhase& p = m_phases[static_cast<size_t>(r.phase)];
    if (!p.seen || p.frames == 0) {
        p.minPhaseCck = r.phaseCck;
        p.maxPhaseCck = r.phaseCck;
        p.firstLineMin = r.firstLine;
        p.firstLineMax = r.firstLine;
    } else {
        p.minPhaseCck = std::min(p.minPhaseCck, r.phaseCck);
        p.maxPhaseCck = std::max(p.maxPhaseCck, r.phaseCck);
        p.firstLineMin = std::min(p.firstLineMin, r.firstLine);
        p.firstLineMax = std::max(p.firstLineMax, r.firstLine);
    }
    p.seen = true;
    ++p.frames;
    p.phaseCck += r.phaseCck;
    p.polls += r.polls;
    p.pollCck += r.pollCck;
    p.blits += r.blits;
    p.blitCck += r.blitCck;
    p.stallCck += r.stallCck;
    p.pollStallCck += r.pollStallCck;
    p.nastyCck += r.nastyCck;
    p.pollNastyCck += r.pollNastyCck;
    ++m_records;
    m_recent.push_back(r);
    while (m_recent.size() > kRecentRecords)
        m_recent.pop_front();
}

void FrameTimingLog::Reset() { *this = FrameTimingLog{}; }

std::string FrameTimingCsvHeader()
{
    // ENGINE9000 writes its cycle unit (512) and the cycle-exact flags here; these records
    // are in colour clocks already, so the unit is 1, and the flags are not known host-side.
    return "E9K-TIMING,1,1";
}

std::string FrameTimingCsvLine(const FrameTimingRecord& r)
{
    return fmt::format("E9K-PHASE,{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}", r.frame, r.flags,
                       r.startLine, r.firstLine, r.presentLine, r.phase, r.phaseCck, r.polls,
                       r.pollCck, r.blits, r.blitCck, r.stallCck, r.pollStallCck, r.nastyCck,
                       r.pollNastyCck);
}

std::string FrameTimingSiteCsvLine(const FrameTimingSite& s)
{
    return fmt::format("E9K-SITE,{},{:06x},{},{},{}", s.phase, s.pc, s.count, s.cycles, s.longest);
}

namespace {

double Round1(double v) { return std::round(v * 10.0) / 10.0; }

} // namespace

nlohmann::json FrameTimingToJson(const FrameTimingLog& log,
                                 const std::vector<FrameTimingSite>& sites,
                                 const std::function<std::string(int phase)>& phaseName,
                                 const std::function<std::string(uint32_t pc)>& where,
                                 int recentFrames)
{
    nlohmann::json phases = nlohmann::json::array();
    const auto& table = log.Phases();
    for (int i = 0; i < FrameTimingLog::kPhases; ++i) {
        const FrameTimingPhase& p = table[static_cast<size_t>(i)];
        if (!p.seen)
            continue;
        const double time = p.PerFrame(p.phaseCck);
        nlohmann::json row;
        row["phase"] = i;
        row["name"] = phaseName ? phaseName(i) : std::string{};
        row["frames"] = p.frames;
        row["cck"] = {{"avg", Round1(time)}, {"min", p.minPhaseCck}, {"max", p.maxPhaseCck}};
        row["lines"] = Round1(time / 227.0);
        row["firstLine"] = {{"min", p.firstLineMin}, {"max", p.firstLineMax}};
        row["blitterPolls"] = {
            {"perFrame", Round1(p.PerFrame(p.polls))},
            {"cck", Round1(p.PerFrame(p.pollCck))},
            {"share", time > 0 ? Round1(100.0 * p.PerFrame(p.pollCck) / time) : 0.0}};
        row["blits"] = {{"perFrame", Round1(p.PerFrame(p.blits))},
                        {"cck", Round1(p.PerFrame(p.blitCck))}};
        row["busStallCck"] = {{"all", Round1(p.PerFrame(p.stallCck))},
                              {"whilePolling", Round1(p.PerFrame(p.pollStallCck))}};
        row["nastyCck"] = {{"all", Round1(p.PerFrame(p.nastyCck))},
                           {"whilePolling", Round1(p.PerFrame(p.pollNastyCck))}};
        phases.push_back(std::move(row));
    }

    std::vector<FrameTimingSite> sorted = sites;
    std::sort(sorted.begin(), sorted.end(), [](const FrameTimingSite& a, const FrameTimingSite& b) {
        return a.cycles > b.cycles;
    });
    nlohmann::json siteRows = nlohmann::json::array();
    for (const auto& s : sorted) {
        nlohmann::json row = {
            {"pc", fmt::format("{:08X}", s.pc)},
            {"phase", s.phase},
            {"polls", s.count},
            {"cck", s.cycles},
            {"longest", s.longest},
            {"avg", s.count ? Round1(static_cast<double>(s.cycles) / s.count) : 0.0}};
        if (where) {
            const std::string w = where(s.pc);
            if (!w.empty())
                row["where"] = w;
        }
        siteRows.push_back(std::move(row));
    }

    nlohmann::json recent = nlohmann::json::array();
    if (recentFrames > 0 && !log.Recent().empty()) {
        // The records of the last `recentFrames` distinct frame numbers, oldest first.
        const auto& rs = log.Recent();
        size_t start = rs.size();
        int framesTaken = 0;
        std::optional<uint32_t> current;
        while (start > 0) {
            const uint32_t f = rs[start - 1].frame;
            if (!current || f != *current) {
                if (framesTaken == recentFrames)
                    break;
                ++framesTaken;
                current = f;
            }
            --start;
        }
        for (size_t i = start; i < rs.size(); ++i) {
            const FrameTimingRecord& r = rs[i];
            recent.push_back({{"frame", r.frame},
                              {"phase", r.phase},
                              {"startLine", r.startLine},
                              {"firstLine", r.firstLine},
                              {"presentLine", r.presentLine},
                              {"nextFrame", r.nextFrame},
                              {"cck", r.phaseCck},
                              {"polls", r.polls},
                              {"pollCck", r.pollCck},
                              {"blits", r.blits},
                              {"blitCck", r.blitCck},
                              {"stallCck", r.stallCck},
                              {"pollStallCck", r.pollStallCck},
                              {"nastyCck", r.nastyCck},
                              {"pollNastyCck", r.pollNastyCck}});
        }
    }

    nlohmann::json out = {{"frames", log.Frames()},
                          {"records", log.Records()},
                          {"dropped", log.Dropped()},
                          {"unit", "colour clocks per presented frame (a line is 227)"},
                          {"phases", std::move(phases)},
                          {"pollSites", std::move(siteRows)}};
    if (recentFrames > 0)
        out["recent"] = std::move(recent);
    return out;
}

} // namespace adm::core
