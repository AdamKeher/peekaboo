#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "CallStackProfiler.h" // CallFrame

namespace adm::core {

class CpuTraceHistory;
class DebugLines;

// Files other tools read: a frame's call stacks for speedscope or Chrome's trace viewer
// (chrome://tracing, Perfetto), line coverage as lcov for genhtml and editor gutters, and the
// CPU trace as text or JSON lines.
namespace profile_export {

// A colour clock (CCK) in microseconds: the unit a frame's lRef counts in (PAL).
constexpr double kCckMicroseconds = 1.0 / 3.546895;

// speedscope's own file format, an "evented" profile of one frame: every call opens and closes.
// Frames with no duration are left out (an open and a close at one instant cannot be ordered).
std::string Speedscope(const std::vector<CallFrame>& frames, const std::string& name);

// Chrome trace-event JSON: one complete ("X") event per call, nested by time.
std::string ChromeTrace(const std::vector<CallFrame>& frames, const std::string& name);

struct LcovStats
{
    size_t files = 0;
    size_t lines = 0; // lines with code
    size_t hit = 0;   // ... that ran
};

using ToRuntimeFn = std::function<std::optional<uint32_t>(uint32_t linkAddr)>;

// lcov tracefile: every line with code, and how many instructions inside it the trace saw run.
// `pcHits` counts executed instructions by runtime PC; `toRuntime` maps a link-time address to
// where the program sits (null: they are the same).
std::string Lcov(const DebugLines& lines, const ToRuntimeFn& toRuntime,
                 const std::unordered_map<uint32_t, uint64_t>& pcHits, LcovStats& stats,
                 const std::string& testName = "");

// The trace history as one instruction a line. `frame` 0 writes every recorded frame;
// `disasm` (optional) names the instruction at a PC. Returns the records written.
size_t WriteTrace(const CpuTraceHistory& history, std::ostream& out, uint64_t frame, bool jsonLines,
                  const std::function<std::string(uint32_t pc)>& disasm = {});

// What an export can be made from; whatever a host lacks stays empty and that kind answers
// that it is unavailable.
struct Sources
{
    const DebugLines* lines = nullptr;
    ToRuntimeFn toRuntime; // null: the program is not relocated (lcov needs it)
    const CpuTraceHistory* history = nullptr;
    // The last traced frame's call frames (the profiler's Flame view) and that frame's number.
    std::function<std::vector<CallFrame>()> flame;
    uint64_t frame = 0;
    std::function<std::string(uint32_t pc)> disasm;
};

// The kinds: "lcov", "speedscope", "chrome", "trace" (text) and "trace-jsonl". Writes `path`
// and answers {ok, kind, path, ...counts} or {error}. `frame` 0 is every recorded frame (lcov,
// trace); the profile kinds are always the last traced frame.
nlohmann::json Export(const Sources& sources, const std::string& kind, const std::string& path,
                      uint64_t frame);

} // namespace profile_export
} // namespace adm::core
