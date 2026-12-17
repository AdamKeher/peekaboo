#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "CallStackProfiler.h" // TraceCf

namespace adm::core {

struct ProgramSymbol;

// One traced instruction, as much of it as a profile needs.
struct ProfileInstr
{
    uint32_t pc = 0;
    uint32_t cycle = 0; // the colour clock it started on (absolute)
    uint32_t sp = 0;    // A7 as it ran
    uint16_t op = 0;    // first opcode word
    uint8_t len = 2;    // bytes
};

// What a PC is charged to: a function of the program, or the memory region it is in when no
// symbol covers it ("[Kickstart ROM]", "[chip RAM]", ...).
struct ProfileFunction
{
    std::string name;
    uint32_t start = 0; // runtime address of the function; a region's base
    bool symbol = false;
};
using ProfileResolveFn = std::function<ProfileFunction(uint32_t pc)>;

ProfileFunction ProfileRegionOf(uint32_t pc);

// A resolver over the program's placed symbols: its functions when it has any, else its
// labels (an assembler program's only names). A PC no symbol covers goes to its region.
ProfileResolveFn MakeSymbolResolver(const std::vector<ProgramSymbol>& symbols);

// Call, return, branch or plain, from the first opcode word alone.
TraceCf ClassifyOpcode(uint16_t op);

/**
 * @brief A CPU profile over any number of frames, built from each frame's CPU trace.
 *
 * Time is colour clocks: an instruction costs the clocks until the next one started (its DMA
 * waits included), so a frame's total is the CPU's share of it, not the frame's length. Calls
 * are unwound from the trace the way the flame chart does (CallStackProfiler): a BSR/JSR
 * pushes, an RTS/RTE pops, an interrupt entry pushes. Each frame's stacks start where the trace
 * starts, so a stack that was already deep at the frame boundary is rooted at its innermost
 * still-running function.
 */
class FrameProfiler
{
public:
    explicit FrameProfiler(ProfileResolveFn resolve = {});

    struct FrameRecord
    {
        uint64_t frame = 0;
        size_t instructions = 0;
        uint64_t cycles = 0;
        bool overflow = false;                                   // the trace buffer filled
        std::vector<std::pair<std::string, uint64_t>> functions; // self cycles, most first
        std::vector<std::pair<std::string, uint64_t>> stacks;    // "outer;inner", most first
    };

    // One frame's trace in execution order; returns that frame's record.
    const FrameRecord& AddFrame(uint64_t frame, const std::vector<ProfileInstr>& trace,
                                bool overflow);

    [[nodiscard]] size_t Frames() const { return m_frames; }
    [[nodiscard]] uint64_t TotalCycles() const { return m_totalCycles; }

    // Every frame so far: functions, hot PCs and stacks by self time, `limit` of each.
    [[nodiscard]] nlohmann::json SummaryJson(size_t limit) const;
    // One frame, compact: what a line of the per-frame stream holds.
    [[nodiscard]] static nlohmann::json FrameJson(const FrameRecord& record, size_t limit);
    // Every frame so far as a speedscope sampled profile (stacks weighted by self time in
    // microseconds), for speedscope.app's flame / left-heavy / sandwich views.
    [[nodiscard]] std::string Speedscope(const std::string& name) const;

private:
    struct Node
    {
        int parent = -1;
        int name = 0;
        uint64_t self = 0;
    };
    struct PcStats
    {
        uint64_t cycles = 0;
        uint64_t count = 0;
    };

    int NameId(const std::string& name);
    int Child(int parent, int name);
    const ProfileFunction& Resolve(uint32_t pc);
    std::string StackName(int node) const;

    ProfileResolveFn m_resolve;
    std::unordered_map<uint32_t, ProfileFunction> m_pcCache;
    std::vector<std::string> m_names;
    std::unordered_map<std::string, int> m_nameIds;
    std::vector<Node> m_nodes; // the call tree of every frame, merged
    std::unordered_map<uint64_t, int> m_children;
    std::unordered_map<int, uint64_t> m_selfByName;
    std::unordered_map<uint32_t, PcStats> m_byPc;
    size_t m_frames = 0;
    size_t m_instructions = 0;
    size_t m_overflowFrames = 0;
    uint64_t m_totalCycles = 0;
    uint64_t m_minFrameCycles = 0;
    uint64_t m_maxFrameCycles = 0;
    FrameRecord m_last;
    CallStackProfiler m_stack;
};

} // namespace adm::core
