#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm::core {

/**
 * @file FrameTiming.h
 * @brief ENGINE9000's frame timing with wait accounting (core 1.111.0, patch 1470).
 *
 * For each checkpoint phase of each frame the program presents: the time spent in it; how
 * much of that the CPU spent polling DMACONR for the blitter (and from which instruction);
 * the blits started in it and how long they ran; and the colour clocks the CPU lost to the
 * blitter on the bus or to blitter-nasty. Checkpoint 0 ($FC0020) starts a frame's phases, a
 * phase runs until the next checkpoint or the present ($FC002C), and the present emits one
 * record per phase. All times are colour clocks.
 */

/// One phase of one presented frame (the core's adm_ft_record_t).
struct FrameTimingRecord
{
    uint32_t frame = 0;       // presents since the capture began, from 1
    uint32_t flags = 0;       // the value written to the present register
    uint16_t startLine = 0;   // vpos at checkpoint 0
    uint16_t firstLine = 0;   // vpos when the phase was first entered this frame
    uint16_t presentLine = 0; // vpos at the present
    int phase = 0;
    bool nextFrame = false; // the picture is the next frame's (the present marker's rule)
    uint32_t phaseCck = 0;
    uint32_t polls = 0;    // blitter polls that ended in this phase
    uint32_t pollCck = 0;  // their time
    uint32_t blits = 0;    // blits started in this phase
    uint32_t blitCck = 0;  // their running time
    uint32_t stallCck = 0; // the CPU kept off the bus by the blitter
    uint32_t pollStallCck = 0;
    uint32_t nastyCck = 0; // blitter-nasty waits
    uint32_t pollNastyCck = 0;
};

/// Where the CPU polled for the blitter, per phase (the core's adm_ft_site_t).
struct FrameTimingSite
{
    uint32_t pc = 0;
    int phase = 0;
    uint32_t count = 0;
    uint64_t cycles = 0;  // in all
    uint64_t longest = 0; // the longest single poll
};

/// Off; on from now; or while the program's start register ($FC0028) is set (ENGINE9000's
/// --frame-timing). The program's exit ($DEAD to $FC0024) ends a capture either way.
enum class FrameTimingMode {
    Off = 0,
    On = 1,
    FollowStart = 2,
};
const char* FrameTimingModeName(FrameTimingMode mode); // "off", "on", "start"
std::optional<FrameTimingMode> ParseFrameTimingMode(std::string_view text);

/// One phase's totals over the frames captured.
struct FrameTimingPhase
{
    bool seen = false;
    uint64_t frames = 0;
    uint64_t phaseCck = 0;
    uint64_t polls = 0;
    uint64_t pollCck = 0;
    uint64_t blits = 0;
    uint64_t blitCck = 0;
    uint64_t stallCck = 0;
    uint64_t pollStallCck = 0;
    uint64_t nastyCck = 0;
    uint64_t pollNastyCck = 0;
    uint32_t minPhaseCck = 0;
    uint32_t maxPhaseCck = 0;
    uint16_t firstLineMin = 0;
    uint16_t firstLineMax = 0;

    /// A total per frame.
    double PerFrame(uint64_t total) const
    {
        return frames ? static_cast<double>(total) / static_cast<double>(frames) : 0.0;
    }
};

/**
 * @brief The phase records drained so far: per-phase totals, and the most recent records.
 */
class FrameTimingLog
{
public:
    static constexpr int kPhases = 64;
    static constexpr size_t kRecentRecords = 4096;

    void Add(const FrameTimingRecord& record);
    void Reset();

    const std::array<FrameTimingPhase, kPhases>& Phases() const { return m_phases; }
    /// Presented frames captured (a capture restarting its count still adds).
    uint64_t Frames() const { return m_frames; }
    uint64_t Records() const { return m_records; }
    uint64_t Dropped() const { return m_dropped; }
    void AddDropped(uint64_t n) { m_dropped += n; }
    const std::deque<FrameTimingRecord>& Recent() const { return m_recent; }
    bool Empty() const { return m_records == 0; }

private:
    std::array<FrameTimingPhase, kPhases> m_phases{};
    std::deque<FrameTimingRecord> m_recent;
    uint64_t m_frames = 0;
    uint64_t m_records = 0;
    uint64_t m_dropped = 0;
    std::optional<uint32_t> m_lastFrame;
};

/// ENGINE9000's CSV records, with colour clocks for its cycle unit: E9K-TIMING (header),
/// E9K-PHASE (one phase of one frame), E9K-SITE (a poll site, at the end of a capture).
std::string FrameTimingCsvHeader();
std::string FrameTimingCsvLine(const FrameTimingRecord& record);
std::string FrameTimingSiteCsvLine(const FrameTimingSite& site);

/// What the console's FT, the Checkpoints window and get_frame_timing reach the timing by
/// (DebuggerView's). A null function: unavailable.
struct FrameTimingHooks
{
    std::function<const FrameTimingLog*()> log;
    std::function<std::vector<FrameTimingSite>()> sites;
    std::function<FrameTimingMode()> mode;
    std::function<bool()> capturing;
    std::function<bool(FrameTimingMode)> setMode; // false: the core has no frame timing
    std::function<void()> reset;
    std::function<std::string(int phase)> phaseName;
    std::function<std::string(uint32_t pc)> where;
};

/// get_frame_timing's answer. `phaseName` names a phase (the checkpoint's name); `where`
/// describes an address (symbol+offset, or empty). `recentFrames`: how many of the last
/// frames' raw records to include.
nlohmann::json FrameTimingToJson(const FrameTimingLog& log,
                                 const std::vector<FrameTimingSite>& sites,
                                 const std::function<std::string(int phase)>& phaseName,
                                 const std::function<std::string(uint32_t pc)>& where,
                                 int recentFrames);

} // namespace adm::core
