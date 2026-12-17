#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace adm::core {

/// One write the core's write log saw during a replay. Mirrors `adm_wlog_entry_t` in patch
/// 1530 byte for byte: the core copies entries out as they are.
struct WriteRecord
{
    uint64_t pos = 0;   // the instruction it happened during (instructions executed before it)
    uint32_t pc = 0;    // the writing instruction for CPU sources, 0 for DMA
    uint32_t addr = 0;  // where the write landed
    uint32_t value = 0; // what was written, right-aligned to `size`
    uint8_t size = 0;   // bytes: 1, 2 or 4
    uint8_t source = 0; // WriteSource
    uint8_t pad[2] = {};
};
static_assert(sizeof(WriteRecord) == 24, "WriteRecord must match adm_wlog_entry_t");

enum class WriteSource : uint8_t { Cpu = 0, Blitter = 1, Disk = 2, Exception = 3 };

/// "CPU", "blitter", "disk" or "exception entry".
const char* WriteSourceName(uint8_t source);
/// Stable JSON key: "cpu", "blitter", "disk", "exception".
const char* WriteSourceKey(uint8_t source);

/**
 * @brief Instruction-level reverse execution: step back, run back to a breakpoint, and find the
 * last writer of an address.
 *
 * Nothing runs the 68000 backwards. A position is the core's instruction count (patch 1530:
 * how many instructions the CPU has executed). Going to position N means restoring the newest
 * frame-history state taken at or before N - the core records the count each frame-start state
 * was taken at, at an instruction boundary - and replaying forward with the frames' recorded
 * input until the core stops before instruction N.
 *
 * **A landing is verified, not assumed.** The core keeps the PC of each recent position in a
 * ring as the machine runs. A seek that comes to rest anywhere other than where the ring says
 * the machine was is reported as a failure rather than presented as history: disk DMA from a
 * real drive or a host directory's filesystem are outside a save state's world, and a replay
 * that diverged is not the past.
 *
 * Pure logic over injected operations, so the whole thing is testable against a fake machine.
 */
class TimeTravel
{
public:
    struct Deps
    {
        /// Instructions executed so far.
        std::function<uint64_t()> position;
        /// Restore the newest recorded frame-start state at or before `target` and set the
        /// position to the one it was taken at (`landed`). False with a reason when history
        /// holds nothing that early.
        std::function<bool(uint64_t target, uint64_t& landed, std::string& error)> restoreBefore;
        /// Arm a stop before the instruction at `target` and run one replayed frame (or what is
        /// left of one). 1 stopped at the target, 0 ran on without reaching it, -1 failed.
        std::function<int(uint64_t target, std::string& error)> runToward;
        /// The PC now.
        std::function<uint32_t()> currentPc;
        /// The PC the core's ring recorded at `pos`; false when the ring no longer holds it.
        std::function<bool(uint64_t pos, uint32_t& pc)> recordedPc;
        /// Newest position below `from`, down to `lo`, whose recorded PC is in `pcs`. False when
        /// none is; `covered` is then the oldest position the ring still reached.
        std::function<bool(uint64_t from, uint64_t lo, const std::vector<uint32_t>& pcs,
                           uint64_t& found, uint64_t& covered)>
            findPc;
        /// The oldest position history can restore.
        std::function<bool(uint64_t& oldest)> oldestPosition;
        /// Silence breakpoints, watchpoints and the trace while history replays.
        std::function<void(bool quiet)> setQuiet;
        /// Log writes overlapping [lo, hi), emptying the log; hi <= lo turns it off.
        std::function<void(uint32_t lo, uint32_t hi)> setWriteWatch;
        /// The writes logged since the watch was set, oldest first.
        std::function<std::vector<WriteRecord>()> takeWrites;
    };

    void SetDeps(Deps deps) { m_deps = std::move(deps); }

    /// Frames one seek may replay before it gives up. A seek replays from the frame-start
    /// state before the target, so this is normally one or two.
    void SetMaxReplayFrames(uint32_t frames) { m_maxReplayFrames = frames ? frames : 1; }
    /// Frames the last-writer search may replay before it stops looking.
    void SetMaxSearchFrames(uint32_t frames) { m_maxSearchFrames = frames ? frames : 1; }

    /// Put the machine at position `target`, verified against the ring.
    bool SeekTo(uint64_t target, std::string& error);

    /// Whether the last seek's landing was checked against the ring. A target older than the
    /// ring (2M instructions, a few seconds) lands unverified rather than failing.
    [[nodiscard]] bool LastSeekVerified() const { return m_lastVerified; }

    /// `count` instructions back from where the machine is.
    bool StepBack(uint32_t count, std::string& error);

    /// Back to the newest earlier position whose PC is one of `pcs`. When none is in reach the
    /// machine stays where it is and the reason says how far back was searched.
    bool ReverseContinue(const std::vector<uint32_t>& pcs, std::string& error);

    struct WriterResult
    {
        bool found = false;
        WriteRecord write;       // the last write before the starting position
        uint64_t from = 0;       // the position the search started from
        uint64_t searchedTo = 0; // the oldest position replayed
        uint32_t frames = 0;     // frames replayed to find it
        bool moved = false;      // the machine was left at the writer rather than at `from`
    };

    /**
     * @brief The last write to [addr, addr + size) before the current position.
     *
     * Replays history newest interval first with the core's write log on, so the cost is in
     * proportion to how long ago the write was. With `seek` the machine is left before the
     * writing instruction; otherwise it is put back where it started.
     */
    bool LastWriter(uint32_t addr, uint32_t size, bool seek, WriterResult& out, std::string& error);

private:
    bool Ready(std::string& error) const;
    bool SeekQuiet(uint64_t target, std::string& error);
    // Replay from the current restore point until the stop at `target` fires.
    bool RunTo(uint64_t target, uint32_t maxFrames, uint32_t& frames, std::string& error);

    Deps m_deps;
    uint32_t m_maxReplayFrames = 8;
    uint32_t m_maxSearchFrames = 1500;
    bool m_lastVerified = false;
};

/// What the console (RSTEP, RRUN, WRITER), MCP and the CPU window drive reverse execution
/// through. Filled by Application from its DebugSession. Each operation returns an error
/// string, empty on success.
struct ReverseHooks
{
    std::function<bool(std::string& why)> available;
    std::function<std::string(uint32_t count)> step;
    /// Back to the newest earlier hit of an enabled PC breakpoint.
    std::function<std::string()> continueBack;
    std::function<std::string(uint32_t addr, uint32_t size, bool seek,
                              TimeTravel::WriterResult& out)>
        lastWriter;
    std::function<uint64_t()> position;
    std::function<bool()> lastVerified;
};

} // namespace adm::core
